#include "engine/media_engine.h"
#include "common/crash_guard.h"
#include "common/win_helpers.h"
#include "engine/blit_shaders.h"
#include "engine/frame_extractor.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace velodesk {
namespace {

struct alignas(16) BlitParamsCB {
    float uvLeft = 0.0f;
    float uvTop = 0.0f;
    float uvRight = 1.0f;
    float uvBottom = 1.0f;
};

[[nodiscard]] bool IsDeviceRemovedHr(HRESULT hr) noexcept {
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET;
}

constexpr uint32_t kMaxRenderFps = 60;
constexpr LONGLONG kMinFrameInterval100Ns = 10000000LL / kMaxRenderFps;
constexpr LONGLONG kDefaultFrameInterval100Ns = 10000000LL / 30;

[[nodiscard]] LONG QueryTypeStride(IMFMediaType* type, UINT32 width, const GUID& subtype) noexcept {
    UINT32 rawStride = 0;
    if (SUCCEEDED(type->GetUINT32(MF_MT_DEFAULT_STRIDE, &rawStride)) && rawStride != 0) {
        return static_cast<LONG>(rawStride);
    }
    LONG computed = 0;
    if (SUCCEEDED(::MFGetStrideForBitmapInfoHeader(subtype.Data1, width, &computed)) && computed != 0) {
        return computed;
    }
    return static_cast<LONG>(width * 4);
}

}  // namespace

MediaEnginePlayer::MediaEnginePlayer() = default;

MediaEnginePlayer::~MediaEnginePlayer() {
    Shutdown();
}

bool MediaEnginePlayer::Initialize(std::wstring* outError) {
    Shutdown();

    wakeEvent_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!wakeEvent_) {
        if (outError) *outError = L"CreateEventW failed: " + FormatHResult(HRESULT_FROM_WIN32(::GetLastError()));
        return false;
    }

    if (!CreateD3DDeviceAndPipeline(outError)) {
        Shutdown();
        return false;
    }

    HRESULT hr = ::MFCreateDXGIDeviceManager(&resetToken_, &dxgiDeviceManager_);
    if (FAILED(hr)) {
        if (outError) *outError = L"MFCreateDXGIDeviceManager failed: " + FormatHResult(hr);
        Shutdown();
        return false;
    }

    hr = dxgiDeviceManager_->ResetDevice(d3dDevice_.Get(), resetToken_);
    if (FAILED(hr)) {
        if (outError) *outError = L"IMFDXGIDeviceManager::ResetDevice failed: " + FormatHResult(hr);
        Shutdown();
        return false;
    }

    stopRequested_.store(false, std::memory_order_release);
    renderThread_ = std::jthread([this]() { RenderThreadMain(); });
    return true;
}

void MediaEnginePlayer::Shutdown() {
    stopRequested_.store(true, std::memory_order_release);
    if (wakeEvent_) {
        ::SetEvent(wakeEvent_);
    }

    if (renderThread_.joinable()) {
        renderThread_.join();
    }

    {
        std::lock_guard lock(engineMutex_);
        sourceReader_.Reset();
        dxgiDeviceManager_.Reset();

        ReleaseD3dDeviceResourcesLocked(/*clearOutputs=*/true);
        currentVideoPath_.clear();
    }

    if (wakeEvent_) {
        ::CloseHandle(wakeEvent_);
        wakeEvent_ = nullptr;
    }

    videoWidth_ = 0;
    videoHeight_ = 0;
    rawFrameWidth_ = 0;
    rawFrameHeight_ = 0;
    apertureX_ = 0;
    apertureY_ = 0;
    cpuFrameStride_ = 0;
    sharedTexWidth_ = 0;
    sharedTexHeight_ = 0;
    sharedTexFormat_ = DXGI_FORMAT_B8G8R8A8_UNORM;
    frameInterval100Ns_ = kDefaultFrameInterval100Ns;
    staticImageMode_.store(false, std::memory_order_release);
    mediaReady_.store(false, std::memory_order_release);
    mediaError_.store(false, std::memory_order_release);
    deviceLost_.store(false, std::memory_order_release);
}

bool MediaEnginePlayer::CreateD3DDeviceAndPipeline(std::wstring* outError) {
    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0
    };

    // Never enable D3D11_CREATE_DEVICE_DEBUG in Release builds to avoid SDK debug-layer overhead.
    D3D_FEATURE_LEVEL achieved{};
    HRESULT hr = ::D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
        levels,
        ARRAYSIZE(levels),
        D3D11_SDK_VERSION,
        &d3dDevice_,
        &achieved,
        &d3dContext_);

    if (FAILED(hr)) {
        hr = ::D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels + 1,
            ARRAYSIZE(levels) - 1,
            D3D11_SDK_VERSION,
            &d3dDevice_,
            &achieved,
            &d3dContext_);
    }

    if (FAILED(hr)) {
        hr = ::D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_WARP,
            nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels + 1,
            ARRAYSIZE(levels) - 1,
            D3D11_SDK_VERSION,
            &d3dDevice_,
            &achieved,
            &d3dContext_);
    }

    if (FAILED(hr)) {
        if (outError) *outError = L"D3D11CreateDevice failed: " + FormatHResult(hr);
        return false;
    }

    if (SUCCEEDED(d3dDevice_.As(&d3dMultithread_))) {
        d3dMultithread_->SetMultithreadProtected(TRUE);
    }

    ComPtr<IDXGIDevice> dxgiDevice;
    hr = d3dDevice_.As(&dxgiDevice);
    if (FAILED(hr)) {
        if (outError) *outError = L"ID3D11Device -> IDXGIDevice failed: " + FormatHResult(hr);
        return false;
    }

    ComPtr<IDXGIDevice1> dxgiDevice1;
    if (SUCCEEDED(dxgiDevice.As(&dxgiDevice1)) && dxgiDevice1) {
        // Prevent DXGI from queuing 3 stale frames on onboard GPUs.
        dxgiDevice1->SetMaximumFrameLatency(1);
    }

    ComPtr<IDXGIAdapter> adapter;
    hr = dxgiDevice->GetAdapter(&adapter);
    if (FAILED(hr)) {
        if (outError) *outError = L"GetAdapter failed: " + FormatHResult(hr);
        return false;
    }

    hr = adapter->GetParent(IID_PPV_ARGS(&dxgiFactory_));
    if (FAILED(hr)) {
        if (outError) *outError = L"GetParent(IDXGIFactory2) failed: " + FormatHResult(hr);
        return false;
    }

    if (FAILED(adapter->EnumOutputs(0, &primaryOutput_)) || !primaryOutput_) {
        // Hybrid laptops may render on an adapter without attached outputs; pick the display-owning adapter output for VBlank.
        ComPtr<IDXGIAdapter> dispAdapter;
        for (UINT ai = 0; dxgiFactory_->EnumAdapters(ai, &dispAdapter) != DXGI_ERROR_NOT_FOUND; ++ai) {
            if (SUCCEEDED(dispAdapter->EnumOutputs(0, &primaryOutput_)) && primaryOutput_) {
                break;
            }
            dispAdapter.Reset();
        }
    }

    hr = d3dDevice_->CreateVertexShader(kBlitVSBytecode, sizeof(kBlitVSBytecode), nullptr, &blitVS_);
    if (SUCCEEDED(hr)) {
        hr = d3dDevice_->CreatePixelShader(kBlitPSBytecode, sizeof(kBlitPSBytecode), nullptr, &blitPS_);
    }
    if (SUCCEEDED(hr)) {
        D3D11_BUFFER_DESC cbDesc{};
        cbDesc.ByteWidth = sizeof(BlitParamsCB);
        cbDesc.Usage = D3D11_USAGE_DEFAULT;
        cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        hr = d3dDevice_->CreateBuffer(&cbDesc, nullptr, &blitCB_);
    }
    if (SUCCEEDED(hr)) {
        D3D11_SAMPLER_DESC sampDesc{};
        sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
        hr = d3dDevice_->CreateSamplerState(&sampDesc, &linearSampler_);
    }
    if (SUCCEEDED(hr)) {
        D3D11_RASTERIZER_DESC rsDesc{};
        rsDesc.FillMode = D3D11_FILL_SOLID;
        rsDesc.CullMode = D3D11_CULL_NONE;
        rsDesc.DepthClipEnable = FALSE;
        hr = d3dDevice_->CreateRasterizerState(&rsDesc, &rasterizerState_);
    }
    if (FAILED(hr)) {
        if (outError) *outError = L"D3D11 blit pipeline setup failed: " + FormatHResult(hr);
        return false;
    }

    return true;
}

bool MediaEnginePlayer::CreateTargetSwapChainLocked(OutputTarget& target) {
    if (!d3dDevice_ || !dxgiFactory_ || !target.hwnd || !::IsWindow(target.hwnd)) {
        return false;
    }

    target.rtv.Reset();
    target.swapChain.Reset();

    dxgiFactory_->MakeWindowAssociation(target.hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);

    DXGI_SWAP_CHAIN_DESC1 scDesc{};
    scDesc.Width = std::max(1u, target.width);
    scDesc.Height = std::max(1u, target.height);
    scDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scDesc.SampleDesc.Count = 1;
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = 2;
    scDesc.Scaling = DXGI_SCALING_STRETCH;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

    HRESULT hr = dxgiFactory_->CreateSwapChainForHwnd(
        d3dDevice_.Get(), target.hwnd, &scDesc, nullptr, nullptr, &target.swapChain);
    if (FAILED(hr)) {
        scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        hr = dxgiFactory_->CreateSwapChainForHwnd(
            d3dDevice_.Get(), target.hwnd, &scDesc, nullptr, nullptr, &target.swapChain);
    }
    if (FAILED(hr) || !target.swapChain) {
        if (IsDeviceRemovedHr(hr)) {
            deviceLost_.store(true, std::memory_order_release);
        }
        return false;
    }

    ComPtr<ID3D11Texture2D> backBuffer;
    hr = target.swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (FAILED(hr)) {
        if (IsDeviceRemovedHr(hr)) {
            deviceLost_.store(true, std::memory_order_release);
        }
        target.swapChain.Reset();
        return false;
    }

    hr = d3dDevice_->CreateRenderTargetView(backBuffer.Get(), nullptr, &target.rtv);
    if (FAILED(hr)) {
        target.swapChain.Reset();
        return false;
    }
    return true;
}

void MediaEnginePlayer::RefreshReaderMediaTypeLocked(bool readNativeAperture) {
    if (!sourceReader_) {
        return;
    }
    const DWORD kVideoStream = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);

    if (readNativeAperture) {
        ComPtr<IMFMediaType> nativeType;
        if (SUCCEEDED(sourceReader_->GetNativeMediaType(kVideoStream, 0, &nativeType)) && nativeType) {
            UINT32 fpsNum = 0;
            UINT32 fpsDen = 0;
            if (SUCCEEDED(::MFGetAttributeRatio(nativeType.Get(), MF_MT_FRAME_RATE, &fpsNum, &fpsDen)) &&
                fpsNum > 0 && fpsDen > 0) {
                const LONGLONG interval = (10000000LL * static_cast<LONGLONG>(fpsDen)) / static_cast<LONGLONG>(fpsNum);
                frameInterval100Ns_ = std::max(kMinFrameInterval100Ns, interval);
            }
            MFVideoArea area{};
            if (SUCCEEDED(nativeType->GetBlob(
                    MF_MT_MINIMUM_DISPLAY_APERTURE,
                    reinterpret_cast<UINT8*>(&area),
                    sizeof(area),
                    nullptr)) &&
                area.Area.cx > 0 && area.Area.cy > 0) {
                apertureX_ = area.OffsetX.value > 0 ? static_cast<UINT>(area.OffsetX.value) : 0u;
                apertureY_ = area.OffsetY.value > 0 ? static_cast<UINT>(area.OffsetY.value) : 0u;
                videoWidth_ = static_cast<UINT>(area.Area.cx);
                videoHeight_ = static_cast<UINT>(area.Area.cy);
            }
        }
    }

    ComPtr<IMFMediaType> curType;
    if (SUCCEEDED(sourceReader_->GetCurrentMediaType(kVideoStream, &curType)) && curType) {
        UINT32 cw = 0;
        UINT32 ch = 0;
        if (SUCCEEDED(::MFGetAttributeSize(curType.Get(), MF_MT_FRAME_SIZE, &cw, &ch)) && cw > 0 && ch > 0) {
            rawFrameWidth_ = cw;
            rawFrameHeight_ = ch;
            GUID subtype = MFVideoFormat_ARGB32;
            if (SUCCEEDED(curType->GetGUID(MF_MT_SUBTYPE, &subtype))) {
                sharedTexFormat_ = (subtype == MFVideoFormat_RGB32)
                    ? DXGI_FORMAT_B8G8R8X8_UNORM
                    : DXGI_FORMAT_B8G8R8A8_UNORM;
            }
            cpuFrameStride_ = QueryTypeStride(curType.Get(), cw, subtype);
            MFVideoArea area{};
            if (SUCCEEDED(curType->GetBlob(
                    MF_MT_MINIMUM_DISPLAY_APERTURE,
                    reinterpret_cast<UINT8*>(&area),
                    sizeof(area),
                    nullptr)) &&
                area.Area.cx > 0 && area.Area.cy > 0) {
                apertureX_ = area.OffsetX.value > 0 ? static_cast<UINT>(area.OffsetX.value) : 0u;
                apertureY_ = area.OffsetY.value > 0 ? static_cast<UINT>(area.OffsetY.value) : 0u;
                videoWidth_ = static_cast<UINT>(area.Area.cx);
                videoHeight_ = static_cast<UINT>(area.Area.cy);
            } else if (videoWidth_ == 0 || videoHeight_ == 0) {
                videoWidth_ = cw;
                videoHeight_ = ch;
            }
        }
    }
}

bool MediaEnginePlayer::OpenSourceReaderLocked(const std::wstring& videoPath, std::wstring* outError) {
    sourceReader_.Reset();
    videoWidth_ = 0;
    videoHeight_ = 0;
    rawFrameWidth_ = 0;
    rawFrameHeight_ = 0;
    apertureX_ = 0;
    apertureY_ = 0;
    cpuFrameStride_ = 0;
    frameInterval100Ns_ = kDefaultFrameInterval100Ns;

    const DWORD kVideoStream = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
    HRESULT lastHr = E_FAIL;

    for (const bool tryD3d : {true, false}) {
        if (tryD3d && !dxgiDeviceManager_) {
            continue;
        }
        ComPtr<IMFAttributes> attrs;
        HRESULT hr = ::MFCreateAttributes(&attrs, 3);
        if (FAILED(hr)) {
            lastHr = hr;
            continue;
        }
        if (tryD3d) {
            attrs->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, dxgiDeviceManager_.Get());
        }
        attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        attrs->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);

        ComPtr<IMFSourceReader> reader;
        DWORD openSeh = 0;
        if (!RunWithSehGuard([&]() noexcept {
                hr = ::MFCreateSourceReaderFromURL(videoPath.c_str(), attrs.Get(), reader.GetAddressOf());
            }, &openSeh)) {
            LogNonFatalDiagnostic(L"MF_PLAYER_OPEN", L"Decoder SEH fault in OpenSourceReaderLocked");
            lastHr = E_FAIL;
            continue;
        }
        if (FAILED(hr) || !reader) {
            lastHr = hr;
            continue;
        }

        // Disable all streams first so audio decoders and WASAPI sessions are never opened.
        reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
        hr = reader->SetStreamSelection(kVideoStream, TRUE);
        if (FAILED(hr)) {
            lastHr = hr;
            continue;
        }

        const GUID kSubtypes[] = {MFVideoFormat_ARGB32, MFVideoFormat_RGB32};
        HRESULT typeHr = E_FAIL;
        for (const GUID& subtype : kSubtypes) {
            ComPtr<IMFMediaType> outType;
            if (FAILED(::MFCreateMediaType(&outType))) {
                continue;
            }
            outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            outType->SetGUID(MF_MT_SUBTYPE, subtype);
            typeHr = reader->SetCurrentMediaType(kVideoStream, nullptr, outType.Get());
            if (SUCCEEDED(typeHr)) {
                break;
            }
        }
        if (FAILED(typeHr)) {
            lastHr = typeHr;
            continue;
        }

        sourceReader_ = std::move(reader);
        RefreshReaderMediaTypeLocked(/*readNativeAperture=*/true);
        return true;
    }

    if (outError) {
        *outError = L"Failed to open video stream: " + FormatHResult(lastHr);
    }
    return false;
}

bool MediaEnginePlayer::EnsureVideoSharedTextureLocked(UINT width, UINT height, DXGI_FORMAT format) {
    if (!d3dDevice_ || width == 0 || height == 0) {
        return false;
    }

    if (sharedFrameTex_ && sharedFrameSrv_ &&
        sharedTexWidth_ == width && sharedTexHeight_ == height && sharedTexFormat_ == format) {
        return true;
    }

    sharedFrameSrv_.Reset();
    sharedFrameTex_.Reset();
    hasRenderedFrame_ = false;

    D3D11_TEXTURE2D_DESC texDesc{};
    texDesc.Width = width;
    texDesc.Height = height;
    texDesc.MipLevels = 1;
    texDesc.ArraySize = 1;
    texDesc.Format = format;
    texDesc.SampleDesc.Count = 1;
    texDesc.Usage = D3D11_USAGE_DEFAULT;
    texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    HRESULT hr = d3dDevice_->CreateTexture2D(&texDesc, nullptr, &sharedFrameTex_);
    if (FAILED(hr) || !sharedFrameTex_) {
        if (IsDeviceRemovedHr(hr)) {
            deviceLost_.store(true, std::memory_order_release);
        }
        return false;
    }

    hr = d3dDevice_->CreateShaderResourceView(sharedFrameTex_.Get(), nullptr, &sharedFrameSrv_);
    if (FAILED(hr) || !sharedFrameSrv_) {
        sharedFrameTex_.Reset();
        return false;
    }

    sharedTexWidth_ = width;
    sharedTexHeight_ = height;
    sharedTexFormat_ = format;
    return true;
}

void MediaEnginePlayer::ReleaseD3dDeviceResourcesLocked(bool clearOutputs) {
    if (clearOutputs) {
        outputs_.clear();
    } else {
        for (auto& t : outputs_) {
            t.rtv.Reset();
            t.swapChain.Reset();
        }
    }
    sharedFrameSrv_.Reset();
    sharedFrameTex_.Reset();
    sharedTexWidth_ = 0;
    sharedTexHeight_ = 0;
    hasRenderedFrame_ = false;
    rasterizerState_.Reset();
    linearSampler_.Reset();
    blitCB_.Reset();
    blitPS_.Reset();
    blitVS_.Reset();
    primaryOutput_.Reset();
    dxgiFactory_.Reset();
    d3dMultithread_.Reset();
    if (d3dContext_) {
        d3dContext_->ClearState();
        d3dContext_->Flush();
        d3dContext_.Reset();
    }
    d3dDevice_.Reset();
}

void MediaEnginePlayer::RedrawCurrentFrameLocked() {
    if (!deviceLost_.load(std::memory_order_acquire) && hasRenderedFrame_ && sharedFrameSrv_) {
        BlitToAllTargetsLocked();
    }
}

bool MediaEnginePlayer::UploadStaticPixelsLocked(UINT imgW, UINT imgH, const std::vector<uint8_t>& pixels) {
    if (!d3dDevice_ || imgW == 0 || imgH == 0 || pixels.size() < static_cast<size_t>(imgW) * imgH * 4) {
        return false;
    }

    sharedFrameSrv_.Reset();
    sharedFrameTex_.Reset();

    D3D11_TEXTURE2D_DESC texDesc{};
    texDesc.Width = imgW;
    texDesc.Height = imgH;
    texDesc.MipLevels = 1;
    texDesc.ArraySize = 1;
    texDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    texDesc.SampleDesc.Count = 1;
    texDesc.Usage = D3D11_USAGE_IMMUTABLE;
    texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA initData{};
    initData.pSysMem = pixels.data();
    initData.SysMemPitch = imgW * 4;

    HRESULT hr = d3dDevice_->CreateTexture2D(&texDesc, &initData, &sharedFrameTex_);
    if (FAILED(hr) || !sharedFrameTex_) {
        if (IsDeviceRemovedHr(hr)) {
            deviceLost_.store(true, std::memory_order_release);
        }
        return false;
    }

    hr = d3dDevice_->CreateShaderResourceView(sharedFrameTex_.Get(), nullptr, &sharedFrameSrv_);
    if (FAILED(hr) || !sharedFrameSrv_) {
        sharedFrameTex_.Reset();
        return false;
    }

    videoWidth_ = imgW;
    videoHeight_ = imgH;
    sharedTexWidth_ = imgW;
    sharedTexHeight_ = imgH;
    sharedTexFormat_ = DXGI_FORMAT_B8G8R8A8_UNORM;
    hasRenderedFrame_ = true;
    return true;
}

bool MediaEnginePlayer::RecoverLostDevice() {
    std::lock_guard lock(engineMutex_);
    if (!dxgiDeviceManager_) {
        return false;
    }

    sourceReader_.Reset();
    ReleaseD3dDeviceResourcesLocked(/*clearOutputs=*/false);

    std::wstring err;
    if (!CreateD3DDeviceAndPipeline(&err)) {
        return false;
    }

    if (FAILED(dxgiDeviceManager_->ResetDevice(d3dDevice_.Get(), resetToken_))) {
        return false;
    }

    for (auto& t : outputs_) {
        static_cast<void>(CreateTargetSwapChainLocked(t));
    }

    deviceLost_.store(false, std::memory_order_release);
    if (staticImageMode_.load(std::memory_order_acquire) && !currentVideoPath_.empty()) {
        UINT maxW = 1920;
        for (const auto& t : outputs_) {
            maxW = std::max(maxW, t.width);
        }
        UINT iw = 0, ih = 0;
        std::vector<uint8_t> pixels;
        if (DecodeStillImageBgra(currentVideoPath_, std::max(3840u, maxW), iw, ih, pixels, nullptr) &&
            UploadStaticPixelsLocked(iw, ih, pixels)) {
            RedrawCurrentFrameLocked();
        }
    } else if (!currentVideoPath_.empty() && OpenSourceReaderLocked(currentVideoPath_, nullptr)) {
        LONGLONG dur = frameInterval100Ns_;
        if (DecodeNextVideoFrameLocked(/*allowLoopSeek=*/false, dur) == DecodeStatus::Ok) {
            RedrawCurrentFrameLocked();
        }
    }
    return true;
}

void MediaEnginePlayer::ReleaseOutputsExcept(const std::vector<HWND>& keepHwnds) {
    std::lock_guard lock(engineMutex_);
    bool releasedAny = false;
    for (auto it = outputs_.begin(); it != outputs_.end();) {
        const bool keep = std::find(keepHwnds.begin(), keepHwnds.end(), it->hwnd) != keepHwnds.end();
        if (!keep) {
            it->rtv.Reset();
            it->swapChain.Reset();
            it = outputs_.erase(it);
            releasedAny = true;
        } else {
            ++it;
        }
    }
    if (releasedAny && d3dContext_) {
        // Flush deferred D3D11 releases immediately so another slot can bind a SwapChain to the freed HWND.
        d3dContext_->ClearState();
        d3dContext_->Flush();
    }
}

bool MediaEnginePlayer::SyncOutputs(const std::vector<OutputTargetDesc>& desiredOutputs) {
    bool needRedraw = false;
    bool allSwapChainsValid = true;
    {
        std::lock_guard lock(engineMutex_);
        std::vector<OutputTarget> nextOutputs;
        nextOutputs.reserve(desiredOutputs.size());
        bool setOrGeometryChanged = false;

        for (const auto& desc : desiredOutputs) {
            if (!desc.hwnd || !::IsWindow(desc.hwnd)) {
                allSwapChainsValid = false;
                continue;
            }
            const UINT targetW = std::max(1u, desc.width);
            const UINT targetH = std::max(1u, desc.height);

            auto it = std::find_if(outputs_.begin(), outputs_.end(), [&](const OutputTarget& existing) {
                return existing.hwnd == desc.hwnd;
            });

            if (it != outputs_.end()) {
                OutputTarget kept = std::move(*it);
                kept.monitorKey = desc.monitorKey;
                kept.monitorRect = desc.monitorRect;
                kept.occluded = desc.occluded;

                if (!kept.swapChain || kept.width != targetW || kept.height != targetH) {
                    kept.width = targetW;
                    kept.height = targetH;
                    kept.rtv.Reset();
                    if (d3dContext_) {
                        d3dContext_->ClearState();
                        d3dContext_->Flush();
                    }
                    if (kept.swapChain) {
                        const HRESULT hr = kept.swapChain->ResizeBuffers(0, targetW, targetH, DXGI_FORMAT_UNKNOWN, 0);
                        if (IsDeviceRemovedHr(hr)) {
                            deviceLost_.store(true, std::memory_order_release);
                            allSwapChainsValid = false;
                        } else if (SUCCEEDED(hr)) {
                            ComPtr<ID3D11Texture2D> backBuffer;
                            if (SUCCEEDED(kept.swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) &&
                                SUCCEEDED(d3dDevice_->CreateRenderTargetView(backBuffer.Get(), nullptr, &kept.rtv))) {
                                setOrGeometryChanged = true;
                            } else {
                                if (!CreateTargetSwapChainLocked(kept)) {
                                    allSwapChainsValid = false;
                                }
                                setOrGeometryChanged = true;
                            }
                        } else {
                            if (!CreateTargetSwapChainLocked(kept)) {
                                allSwapChainsValid = false;
                            }
                            setOrGeometryChanged = true;
                        }
                    } else {
                        if (!CreateTargetSwapChainLocked(kept)) {
                            allSwapChainsValid = false;
                        }
                        setOrGeometryChanged = true;
                    }
                }
                nextOutputs.push_back(std::move(kept));
            } else {
                OutputTarget added;
                added.monitorKey = desc.monitorKey;
                added.hwnd = desc.hwnd;
                added.width = targetW;
                added.height = targetH;
                added.monitorRect = desc.monitorRect;
                added.occluded = desc.occluded;
                if (!CreateTargetSwapChainLocked(added)) {
                    allSwapChainsValid = false;
                }
                setOrGeometryChanged = true;
                nextOutputs.push_back(std::move(added));
            }
        }

        if (nextOutputs.size() != outputs_.size()) {
            setOrGeometryChanged = true;
        }
        outputs_ = std::move(nextOutputs);
        if (d3dContext_ && setOrGeometryChanged) {
            d3dContext_->Flush();
        }
        needRedraw = setOrGeometryChanged;

        if (needRedraw) {
            RedrawCurrentFrameLocked();
        }
    }

    if (needRedraw && wakeEvent_) {
        ::SetEvent(wakeEvent_);
    }
    return allSwapChainsValid;
}

void MediaEnginePlayer::UpdateOutputOcclusion(const std::vector<std::wstring>& occludedKeys, bool allPaused) {
    bool wokeUnoccluded = false;
    {
        std::lock_guard lock(engineMutex_);
        for (auto& target : outputs_) {
            const bool isOccluded =
                std::find(occludedKeys.begin(), occludedKeys.end(), target.monitorKey) != occludedKeys.end();
            if (target.occluded && !isOccluded && !allPaused) {
                wokeUnoccluded = true;
            }
            target.occluded = isOccluded;
        }
        if (wokeUnoccluded) {
            RedrawCurrentFrameLocked();
        }
    }
    SetPaused(allPaused);
}

bool MediaEnginePlayer::LoadSource(
    const std::wstring& videoPath,
    bool fillModeCrop,
    bool startPlaying,
    std::wstring* outError) {

    {
        std::lock_guard lock(engineMutex_);
        if (!d3dDevice_) {
            if (outError) *outError = L"D3D11 device is not initialized.";
            return false;
        }

        currentVideoPath_ = videoPath;
        fillModeCrop_.store(fillModeCrop, std::memory_order_release);
        paused_.store(!startPlaying, std::memory_order_release);
        staticImageMode_.store(false, std::memory_order_release);
        mediaReady_.store(false, std::memory_order_release);
        mediaError_.store(false, std::memory_order_release);
        hasRenderedFrame_ = false;
        sharedFrameSrv_.Reset();
        sharedFrameTex_.Reset();
        sharedTexWidth_ = 0;
        sharedTexHeight_ = 0;

        if (!OpenSourceReaderLocked(videoPath, outError)) {
            mediaError_.store(true, std::memory_order_release);
            return false;
        }

        LONGLONG firstDur = frameInterval100Ns_;
        const DecodeStatus firstStatus = DecodeNextVideoFrameLocked(/*allowLoopSeek=*/false, firstDur);
        if (firstStatus != DecodeStatus::Ok || !hasRenderedFrame_) {
            sourceReader_.Reset();
            mediaError_.store(true, std::memory_order_release);
            if (outError && outError->empty()) {
                *outError = L"Video stream contains no decodable frames.";
            }
            return false;
        }

        mediaReady_.store(true, std::memory_order_release);
        RedrawCurrentFrameLocked();
    }

    if (wakeEvent_) {
        ::SetEvent(wakeEvent_);
    }
    return true;
}

bool MediaEnginePlayer::LoadStillImage(
    const std::wstring& imagePath,
    bool fillModeCrop,
    std::wstring* outError) {

    UINT maxTargetW = 1920;
    {
        std::lock_guard lock(engineMutex_);
        for (const auto& t : outputs_) {
            maxTargetW = std::max(maxTargetW, t.width);
        }
    }

    UINT imgW = 0;
    UINT imgH = 0;
    std::vector<uint8_t> pixels;
    if (!DecodeStillImageBgra(imagePath, std::max(3840u, maxTargetW), imgW, imgH, pixels, outError)) {
        mediaError_.store(true, std::memory_order_release);
        mediaReady_.store(false, std::memory_order_release);
        return false;
    }

    {
        std::lock_guard lock(engineMutex_);
        if (!d3dDevice_) {
            if (outError) *outError = L"D3D11 device is not initialized.";
            return false;
        }

        staticImageMode_.store(true, std::memory_order_release);
        paused_.store(false, std::memory_order_release);
        fillModeCrop_.store(fillModeCrop, std::memory_order_release);
        mediaError_.store(false, std::memory_order_release);
        currentVideoPath_ = imagePath;

        sourceReader_.Reset();
        rawFrameWidth_ = 0;
        rawFrameHeight_ = 0;
        apertureX_ = 0;
        apertureY_ = 0;
        cpuFrameStride_ = 0;

        if (!UploadStaticPixelsLocked(imgW, imgH, pixels)) {
            mediaReady_.store(false, std::memory_order_release);
            mediaError_.store(true, std::memory_order_release);
            if (outError) *outError = L"Failed to upload static wallpaper texture.";
            return false;
        }

        mediaReady_.store(true, std::memory_order_release);
        RedrawCurrentFrameLocked();
    }

    if (wakeEvent_) {
        ::SetEvent(wakeEvent_);
    }
    return true;
}

void MediaEnginePlayer::ClearSource() {
    paused_.store(true, std::memory_order_release);
    staticImageMode_.store(false, std::memory_order_release);
    mediaReady_.store(false, std::memory_order_release);
    mediaError_.store(false, std::memory_order_release);

    {
        std::lock_guard lock(engineMutex_);
        currentVideoPath_.clear();
        videoWidth_ = 0;
        videoHeight_ = 0;
        rawFrameWidth_ = 0;
        rawFrameHeight_ = 0;
        apertureX_ = 0;
        apertureY_ = 0;
        cpuFrameStride_ = 0;
        sharedTexWidth_ = 0;
        sharedTexHeight_ = 0;
        hasRenderedFrame_ = false;
        sharedFrameSrv_.Reset();
        sharedFrameTex_.Reset();
        sourceReader_.Reset();
    }

    if (wakeEvent_) {
        ::SetEvent(wakeEvent_);
    }
}

void MediaEnginePlayer::SetPaused(bool paused) {
    const bool prev = paused_.exchange(paused, std::memory_order_acq_rel);
    if (prev == paused || staticImageMode_.load(std::memory_order_acquire)) {
        return;
    }

    if (!paused && wakeEvent_) {
        ::SetEvent(wakeEvent_);
    }
}

void MediaEnginePlayer::SetFillModeCrop(bool crop) {
    const bool prev = fillModeCrop_.exchange(crop, std::memory_order_acq_rel);
    if (prev == crop) {
        return;
    }
    {
        std::lock_guard lock(engineMutex_);
        RedrawCurrentFrameLocked();
    }
    if (wakeEvent_) {
        ::SetEvent(wakeEvent_);
    }
}

void MediaEnginePlayer::RedrawIfStatic() {
    if (!staticImageMode_.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard lock(engineMutex_);
    RedrawCurrentFrameLocked();
}

MediaEnginePlayer::UvRect MediaEnginePlayer::ComputeCropUvRect(
    UINT videoW,
    UINT videoH,
    UINT targetW,
    UINT targetH) noexcept {

    if (videoW == 0 || videoH == 0 || targetW == 0 || targetH == 0) {
        return UvRect{0.0f, 0.0f, 1.0f, 1.0f};
    }

    const double videoAspect = static_cast<double>(videoW) / static_cast<double>(videoH);
    const double targetAspect = static_cast<double>(targetW) / static_cast<double>(targetH);
    if (std::abs(videoAspect - targetAspect) < 1e-4) {
        return UvRect{0.0f, 0.0f, 1.0f, 1.0f};
    }

    if (videoAspect > targetAspect) {
        const float visible = static_cast<float>(targetAspect / videoAspect);
        const float margin = (1.0f - visible) * 0.5f;
        return UvRect{margin, 0.0f, 1.0f - margin, 1.0f};
    }

    const float visible = static_cast<float>(videoAspect / targetAspect);
    const float margin = (1.0f - visible) * 0.5f;
    return UvRect{0.0f, margin, 1.0f, 1.0f - margin};
}

bool MediaEnginePlayer::UploadSampleLocked(IMFSample* sample) {
    if (!sample || !d3dDevice_ || !d3dContext_) {
        return false;
    }

    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(sample->GetBufferByIndex(0, &buf)) || !buf) {
        return false;
    }

    ComPtr<IMFDXGIBuffer> dxgiBuf;
    if (SUCCEEDED(buf.As(&dxgiBuf)) && dxgiBuf) {
        UINT subIdx = 0;
        dxgiBuf->GetSubresourceIndex(&subIdx);
        ComPtr<ID3D11Texture2D> srcTex;
        if (SUCCEEDED(dxgiBuf->GetResource(IID_PPV_ARGS(&srcTex))) && srcTex) {
            D3D11_TEXTURE2D_DESC srcDesc{};
            srcTex->GetDesc(&srcDesc);
            const UINT copyW = (videoWidth_ > 0 && videoWidth_ <= srcDesc.Width) ? videoWidth_ : srcDesc.Width;
            const UINT copyH = (videoHeight_ > 0 && videoHeight_ <= srcDesc.Height) ? videoHeight_ : srcDesc.Height;
            const UINT copyX = (apertureX_ + copyW <= srcDesc.Width) ? apertureX_ : 0u;
            const UINT copyY = (apertureY_ + copyH <= srcDesc.Height) ? apertureY_ : 0u;
            const DXGI_FORMAT fmt = (srcDesc.Format != DXGI_FORMAT_UNKNOWN) ? srcDesc.Format : sharedTexFormat_;
            if (!EnsureVideoSharedTextureLocked(copyW, copyH, fmt)) {
                return false;
            }
            const D3D11_BOX box{copyX, copyY, 0, copyX + copyW, copyY + copyH, 1};
            d3dContext_->CopySubresourceRegion(sharedFrameTex_.Get(), 0, 0, 0, 0, srcTex.Get(), subIdx, &box);
            videoWidth_ = copyW;
            videoHeight_ = copyH;
            hasRenderedFrame_ = true;
            return true;
        }
    }

    const UINT copyW = (videoWidth_ > 0 && videoWidth_ <= rawFrameWidth_) ? videoWidth_ : rawFrameWidth_;
    const UINT copyH = (videoHeight_ > 0 && videoHeight_ <= rawFrameHeight_) ? videoHeight_ : rawFrameHeight_;
    if (copyW == 0 || copyH == 0) {
        return false;
    }
    const UINT copyX = (apertureX_ + copyW <= rawFrameWidth_) ? apertureX_ : 0u;
    const UINT copyY = (apertureY_ + copyH <= rawFrameHeight_) ? apertureY_ : 0u;
    if (!EnsureVideoSharedTextureLocked(copyW, copyH, sharedTexFormat_)) {
        return false;
    }

    BYTE* data = nullptr;
    LONG stride = cpuFrameStride_ != 0 ? cpuFrameStride_ : static_cast<LONG>(rawFrameWidth_ * 4);
    DWORD maxLen = 0;
    DWORD curLen = 0;

    ComPtr<IMF2DBuffer> buf2d;
    bool locked2d = false;
    bool locked1d = false;
    if (SUCCEEDED(buf.As(&buf2d)) && buf2d && SUCCEEDED(buf2d->Lock2D(&data, &stride))) {
        locked2d = true;
    } else if (SUCCEEDED(buf->Lock(&data, &maxLen, &curLen))) {
        locked1d = true;
    }

    bool ok = false;
    if (data && (locked2d || locked1d)) {
        const LONG absStride = stride >= 0 ? stride : -stride;
        if (locked2d || curLen >= static_cast<DWORD>(absStride) * rawFrameHeight_) {
            if (stride >= 0) {
                const BYTE* topLeft = data + static_cast<size_t>(copyY) * static_cast<size_t>(stride) +
                                      static_cast<size_t>(copyX) * 4;
                d3dContext_->UpdateSubresource(
                    sharedFrameTex_.Get(), 0, nullptr, topLeft, static_cast<UINT>(stride), 0);
                ok = true;
            } else {
                const size_t rowBytes = static_cast<size_t>(copyW) * 4;
                std::vector<uint8_t> flipped(rowBytes * copyH);
                const BYTE* bottomStart = data + static_cast<size_t>(rawFrameHeight_ - 1) * static_cast<size_t>(absStride);
                for (UINT y = 0; y < copyH; ++y) {
                    const BYTE* srcRow = bottomStart - static_cast<size_t>(copyY + y) * static_cast<size_t>(absStride) +
                                         static_cast<size_t>(copyX) * 4;
                    std::memcpy(flipped.data() + static_cast<size_t>(y) * rowBytes, srcRow, rowBytes);
                }
                d3dContext_->UpdateSubresource(
                    sharedFrameTex_.Get(), 0, nullptr, flipped.data(), static_cast<UINT>(rowBytes), 0);
                ok = true;
            }
        }
    }

    if (locked2d) {
        buf2d->Unlock2D();
    } else if (locked1d) {
        buf->Unlock();
    }

    if (ok) {
        videoWidth_ = copyW;
        videoHeight_ = copyH;
        hasRenderedFrame_ = true;
    }
    return ok;
}

MediaEnginePlayer::DecodeStatus MediaEnginePlayer::DecodeNextVideoFrameLocked(
    bool allowLoopSeek,
    LONGLONG& outDuration100Ns) {

    if (!sourceReader_) {
        return DecodeStatus::Error;
    }

    const DWORD kVideoStream = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
    for (int attempt = 0; attempt < 4; ++attempt) {
        DWORD streamIdx = 0;
        DWORD flags = 0;
        LONGLONG sampleTs = 0;
        ComPtr<IMFSample> sample;
        HRESULT hr = E_FAIL;
        DWORD readSeh = 0;
        if (!RunWithSehGuard([&]() noexcept {
                hr = sourceReader_->ReadSample(kVideoStream, 0, &streamIdx, &flags, &sampleTs, sample.GetAddressOf());
            }, &readSeh)) {
            LogNonFatalDiagnostic(L"MF_PLAYER_READ", L"Decoder SEH fault in ReadSample");
            return DecodeStatus::Error;
        }
        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ERROR)) {
            if (IsDeviceRemovedHr(hr)) {
                deviceLost_.store(true, std::memory_order_release);
            }
            return DecodeStatus::Error;
        }

        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            RefreshReaderMediaTypeLocked(/*readNativeAperture=*/false);
        }

        if ((flags & MF_SOURCE_READERF_ENDOFSTREAM) && !sample) {
            if (!allowLoopSeek) {
                return DecodeStatus::EndOfStream;
            }
            PROPVARIANT pos{};
            ::PropVariantInit(&pos);
            pos.vt = VT_I8;
            pos.hVal.QuadPart = 0;
            const HRESULT seekHr = sourceReader_->SetCurrentPosition(GUID_NULL, pos);
            ::PropVariantClear(&pos);
            if (FAILED(seekHr)) {
                return DecodeStatus::Error;
            }
            return DecodeNextVideoFrameLocked(/*allowLoopSeek=*/false, outDuration100Ns);
        }

        if (!sample) {
            continue;
        }

        LONGLONG dur = 0;
        if (FAILED(sample->GetSampleDuration(&dur)) || dur <= 0) {
            dur = frameInterval100Ns_;
        }
        outDuration100Ns = std::max(kMinFrameInterval100Ns, dur);

        if (!UploadSampleLocked(sample.Get())) {
            return DecodeStatus::Error;
        }
        return DecodeStatus::Ok;
    }

    return DecodeStatus::NoFrame;
}

void MediaEnginePlayer::BlitToAllTargetsLocked() {
    if (!d3dContext_ || !sharedFrameSrv_ || !hasRenderedFrame_ || outputs_.empty()) {
        return;
    }

    d3dContext_->IASetInputLayout(nullptr);
    d3dContext_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    d3dContext_->VSSetShader(blitVS_.Get(), nullptr, 0);
    d3dContext_->VSSetConstantBuffers(0, 1, blitCB_.GetAddressOf());
    d3dContext_->PSSetShader(blitPS_.Get(), nullptr, 0);
    d3dContext_->PSSetShaderResources(0, 1, sharedFrameSrv_.GetAddressOf());
    d3dContext_->PSSetSamplers(0, 1, linearSampler_.GetAddressOf());
    d3dContext_->RSSetState(rasterizerState_.Get());

    for (auto& target : outputs_) {
        if (!target.occluded) {
            BlitToSingleTargetLocked(target);
        }
    }

    // Unbind SRV & RTV immediately after pass so next TransferVideoFrame has no resource read/write hazard.
    ID3D11ShaderResourceView* nullSrv = nullptr;
    d3dContext_->PSSetShaderResources(0, 1, &nullSrv);
    d3dContext_->OMSetRenderTargets(0, nullptr, nullptr);
}

void MediaEnginePlayer::BlitToSingleTargetLocked(OutputTarget& target) {
    if (!target.swapChain || !target.rtv || target.width == 0 || target.height == 0) {
        return;
    }

    const bool cropMode = fillModeCrop_.load(std::memory_order_acquire);
    UvRect uv{0.0f, 0.0f, 1.0f, 1.0f};

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = static_cast<float>(target.width);
    vp.Height = static_cast<float>(target.height);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;

    if (cropMode) {
        uv = ComputeCropUvRect(videoWidth_, videoHeight_, target.width, target.height);
    } else if (videoWidth_ > 0 && videoHeight_ > 0) {
        static constexpr float kBlack[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        d3dContext_->ClearRenderTargetView(target.rtv.Get(), kBlack);
        const double videoAspect = static_cast<double>(videoWidth_) / static_cast<double>(videoHeight_);
        const double targetAspect = static_cast<double>(target.width) / static_cast<double>(target.height);
        if (videoAspect > targetAspect) {
            const float fitH = static_cast<float>(static_cast<double>(target.width) / videoAspect);
            vp.TopLeftY = (vp.Height - fitH) * 0.5f;
            vp.Height = fitH;
        } else if (videoAspect < targetAspect) {
            const float fitW = static_cast<float>(static_cast<double>(target.height) * videoAspect);
            vp.TopLeftX = (vp.Width - fitW) * 0.5f;
            vp.Width = fitW;
        }
    }

    const BlitParamsCB cb{uv.left, uv.top, uv.right, uv.bottom};
    d3dContext_->UpdateSubresource(blitCB_.Get(), 0, nullptr, &cb, 0, 0);
    d3dContext_->RSSetViewports(1, &vp);
    d3dContext_->OMSetRenderTargets(1, target.rtv.GetAddressOf(), nullptr);
    d3dContext_->Draw(3, 0);

    const HRESULT hr = target.swapChain->Present(0, 0);
    if (IsDeviceRemovedHr(hr)) {
        deviceLost_.store(true, std::memory_order_release);
    }
}

void MediaEnginePlayer::RenderThreadMain() {
    try {
        ComInitializer comInit(COINIT_MULTITHREADED);

        LARGE_INTEGER qpcFreq{};
        ::QueryPerformanceFrequency(&qpcFreq);
        LONGLONG nextDueQpc = 0;

        while (!stopRequested_.load(std::memory_order_acquire)) {
            if (deviceLost_.load(std::memory_order_acquire)) {
                if (!RecoverLostDevice()) {
                    ::WaitForSingleObject(wakeEvent_, 250);
                    continue;
                }
                nextDueQpc = 0;
            }

            const bool isPaused = paused_.load(std::memory_order_acquire);
            const bool isStatic = staticImageMode_.load(std::memory_order_acquire);
            const bool isReady = mediaReady_.load(std::memory_order_acquire);
            const bool isErrored = mediaError_.load(std::memory_order_acquire);

            if (isPaused || isStatic || !isReady || isErrored) {
                nextDueQpc = 0;
                ::WaitForSingleObject(wakeEvent_, INFINITE);
                continue;
            }

            LARGE_INTEGER nowQpc{};
            ::QueryPerformanceCounter(&nowQpc);
            if (qpcFreq.QuadPart > 0) {
                if (nextDueQpc == 0 || (nowQpc.QuadPart - nextDueQpc) > (qpcFreq.QuadPart / 10)) {
                    nextDueQpc = nowQpc.QuadPart;
                }

                const LONGLONG toleranceQpc = qpcFreq.QuadPart / 2000;  // 0.5 ms
                while (nowQpc.QuadPart + toleranceQpc < nextDueQpc) {
                    const double remainMs =
                        static_cast<double>(nextDueQpc - nowQpc.QuadPart) * 1000.0 /
                        static_cast<double>(qpcFreq.QuadPart);
                    if (remainMs > 12.0) {
                        const DWORD sleepMs = static_cast<DWORD>(remainMs - 8.0);
                        ::WaitForSingleObject(wakeEvent_, sleepMs);
                    } else {
                        bool vblankWaited = false;
                        if (primaryOutput_) {
                            LARGE_INTEGER vbStart{};
                            ::QueryPerformanceCounter(&vbStart);
                            if (SUCCEEDED(primaryOutput_->WaitForVBlank())) {
                                LARGE_INTEGER vbEnd{};
                                ::QueryPerformanceCounter(&vbEnd);
                                const double vbMs =
                                    static_cast<double>(vbEnd.QuadPart - vbStart.QuadPart) * 1000.0 /
                                    static_cast<double>(qpcFreq.QuadPart);
                                vblankWaited = (vbMs >= 0.5);
                            }
                        }
                        if (!vblankWaited) {
                            ::WaitForSingleObject(wakeEvent_, std::max<DWORD>(1u, static_cast<DWORD>(remainMs)));
                        }
                    }

                    if (stopRequested_.load(std::memory_order_acquire) ||
                        paused_.load(std::memory_order_acquire) ||
                        staticImageMode_.load(std::memory_order_acquire)) {
                        break;
                    }
                    ::QueryPerformanceCounter(&nowQpc);
                }
            }

            if (stopRequested_.load(std::memory_order_acquire) ||
                paused_.load(std::memory_order_acquire) ||
                staticImageMode_.load(std::memory_order_acquire)) {
                nextDueQpc = 0;
                continue;
            }

            LONGLONG frameDur100Ns = frameInterval100Ns_;
            DecodeStatus status = DecodeStatus::NoFrame;
            {
                std::lock_guard lock(engineMutex_);
                if (!sourceReader_ || outputs_.empty() ||
                    paused_.load(std::memory_order_acquire) ||
                    staticImageMode_.load(std::memory_order_acquire)) {
                    continue;
                }
                status = DecodeNextVideoFrameLocked(/*allowLoopSeek=*/true, frameDur100Ns);
                if (status == DecodeStatus::Ok) {
                    BlitToAllTargetsLocked();
                }
            }

            if (status == DecodeStatus::Error) {
                mediaError_.store(true, std::memory_order_release);
                nextDueQpc = 0;
            } else if (status == DecodeStatus::Ok && qpcFreq.QuadPart > 0) {
                const LONGLONG clampedDur = std::max(kMinFrameInterval100Ns, frameDur100Ns);
                const LONGLONG stepQpc = std::max<LONGLONG>(1, (clampedDur * qpcFreq.QuadPart) / 10000000LL);
                nextDueQpc += stepQpc;
            }
        }
    } catch (const std::exception& ex) {
        LogNonFatalDiagnostic(L"RENDER_THREAD", Utf8ToWide(ex.what()).c_str());
        mediaError_.store(true, std::memory_order_release);
    } catch (...) {
        LogNonFatalDiagnostic(L"RENDER_THREAD", L"Unhandled C++ exception in RenderThreadMain");
        mediaError_.store(true, std::memory_order_release);
    }
}

}  // namespace velodesk
