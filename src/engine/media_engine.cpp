#include "engine/media_engine.h"
#include "common/win_helpers.h"
#include "engine/blit_shaders.h"
#include "engine/frame_extractor.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwctype>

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

}  // namespace

class MediaEngineNotifyImpl final : public IMFMediaEngineNotify {
public:
    explicit MediaEngineNotifyImpl(MediaEnginePlayer* owner) noexcept : owner_(owner) {}

    void Detach() noexcept { owner_.store(nullptr, std::memory_order_release); }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEngineNotify)) {
            *ppv = static_cast<IMFMediaEngineNotify*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return refCount_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    STDMETHODIMP_(ULONG) Release() override {
        const ULONG count = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (count == 0) {
            delete this;
        }
        return count;
    }

    STDMETHODIMP EventNotify(DWORD event, DWORD_PTR /*param1*/, DWORD /*param2*/) override {
        if (auto* owner = owner_.load(std::memory_order_acquire)) {
            owner->OnMediaEngineEvent(event);
        }
        return S_OK;
    }

private:
    ~MediaEngineNotifyImpl() = default;

    std::atomic<ULONG> refCount_{1};
    std::atomic<MediaEnginePlayer*> owner_{nullptr};
};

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

    if (!CreateMediaEngine(outError)) {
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

    if (notifyCallback_) {
        static_cast<MediaEngineNotifyImpl*>(notifyCallback_.Get())->Detach();
    }

    {
        std::lock_guard lock(engineMutex_);
        if (mediaEngine_) {
            mediaEngine_->Shutdown();
            mediaEngine_.Reset();
        }
        notifyCallback_.Reset();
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
    sharedTexWidth_ = 0;
    sharedTexHeight_ = 0;
    staticImageMode_.store(false, std::memory_order_release);
    mediaReady_.store(false, std::memory_order_release);
    mediaError_.store(false, std::memory_order_release);
    prewarmFramePending_.store(false, std::memory_order_release);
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

void MediaEnginePlayer::ComputeDesiredSharedTextureSizeLocked(UINT& outW, UINT& outH) const noexcept {
    outW = videoWidth_;
    outH = videoHeight_;
    if (videoWidth_ == 0 || videoHeight_ == 0) {
        return;
    }

    UINT boundW = 1920;
    UINT boundH = 1080;
    if (!outputs_.empty()) {
        boundW = 0;
        boundH = 0;
        for (const auto& t : outputs_) {
            boundW = std::max(boundW, t.width);
            boundH = std::max(boundH, t.height);
        }
        if (boundW == 0) boundW = 1920;
        if (boundH == 0) boundH = 1080;
    }

    const double sx = static_cast<double>(boundW) / static_cast<double>(videoWidth_);
    const double sy = static_cast<double>(boundH) / static_cast<double>(videoHeight_);
    const double scale = std::min(1.0, fillModeCrop_.load(std::memory_order_acquire) ? std::max(sx, sy) : std::min(sx, sy));
    if (scale >= 0.999) {
        return;
    }

    const UINT scaledW = std::max(2u, (static_cast<UINT>(std::round(static_cast<double>(videoWidth_) * scale))) & ~1u);
    const UINT scaledH = std::max(2u, (static_cast<UINT>(std::round(static_cast<double>(videoHeight_) * scale))) & ~1u);
    outW = std::min(videoWidth_, scaledW);
    outH = std::min(videoHeight_, scaledH);
}

bool MediaEnginePlayer::EnsureSharedFrameTextureLocked() {
    if (!d3dDevice_ || videoWidth_ == 0 || videoHeight_ == 0) {
        return false;
    }

    UINT desiredW = videoWidth_;
    UINT desiredH = videoHeight_;
    ComputeDesiredSharedTextureSizeLocked(desiredW, desiredH);

    if (sharedFrameTex_ && sharedFrameSrv_ && sharedTexWidth_ == desiredW && sharedTexHeight_ == desiredH) {
        return true;
    }

    sharedFrameSrv_.Reset();
    sharedFrameTex_.Reset();
    hasRenderedFrame_ = false;

    D3D11_TEXTURE2D_DESC texDesc{};
    texDesc.Width = desiredW;
    texDesc.Height = desiredH;
    texDesc.MipLevels = 1;
    texDesc.ArraySize = 1;
    texDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    texDesc.SampleDesc.Count = 1;
    texDesc.SampleDesc.Quality = 0;
    texDesc.Usage = D3D11_USAGE_DEFAULT;
    texDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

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

    sharedTexWidth_ = desiredW;
    sharedTexHeight_ = desiredH;
    return true;
}

bool MediaEnginePlayer::CreateMediaEngine(std::wstring* outError) {
    ComPtr<IMFMediaEngineClassFactory> factory;
    HRESULT hr = ::CoCreateInstance(
        CLSID_MFMediaEngineClassFactory,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        if (outError) *outError = L"CoCreateInstance(CLSID_MFMediaEngineClassFactory) failed: " + FormatHResult(hr);
        return false;
    }

    ComPtr<IMFAttributes> attrs;
    hr = ::MFCreateAttributes(&attrs, 3);
    if (FAILED(hr)) {
        if (outError) *outError = L"MFCreateAttributes failed: " + FormatHResult(hr);
        return false;
    }

    notifyCallback_.Attach(new MediaEngineNotifyImpl(this));
    hr = attrs->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notifyCallback_.Get());
    if (SUCCEEDED(hr)) {
        hr = attrs->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, dxgiDeviceManager_.Get());
    }
    if (SUCCEEDED(hr)) {
        hr = attrs->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);
    }
    if (FAILED(hr)) {
        if (outError) *outError = L"Failed to configure MediaEngine attributes: " + FormatHResult(hr);
        return false;
    }

    hr = factory->CreateInstance(0, attrs.Get(), &mediaEngine_);
    if (FAILED(hr)) {
        if (outError) *outError = L"IMFMediaEngineClassFactory::CreateInstance failed: " + FormatHResult(hr);
        return false;
    }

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
    usedDirectPathLast_ = false;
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
    if (deviceLost_.load(std::memory_order_acquire)) {
        return;
    }
    if (hasRenderedFrame_ && sharedFrameSrv_) {
        BlitToAllTargetsLocked();
    } else if (usedDirectPathLast_ && mediaReady_.load(std::memory_order_acquire) &&
               outputs_.size() == 1 && !outputs_[0].occluded) {
        static_cast<void>(TryDirectSingleTargetTransferLocked(outputs_[0]));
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
    hasRenderedFrame_ = true;
    usedDirectPathLast_ = false;
    return true;
}

bool MediaEnginePlayer::RecoverLostDevice() {
    std::lock_guard lock(engineMutex_);
    if (!dxgiDeviceManager_) {
        return false;
    }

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
    bool muted,
    double volume,
    bool fillModeCrop,
    bool startPlaying,
    std::wstring* outError) {

    std::wstring url;
    if (!ToFileUrl(videoPath, url)) {
        url = videoPath;
    }

    {
        std::lock_guard lock(engineMutex_);
        if (!mediaEngine_) {
            if (outError) *outError = L"MediaEngine is not initialized.";
            return false;
        }

        currentVideoPath_ = videoPath;
        currentVolume_ = std::clamp(volume, 0.0, 1.0);
        muted_.store(muted, std::memory_order_release);
        fillModeCrop_.store(fillModeCrop, std::memory_order_release);
        paused_.store(!startPlaying, std::memory_order_release);
        staticImageMode_.store(false, std::memory_order_release);
        mediaReady_.store(false, std::memory_order_release);
        mediaError_.store(false, std::memory_order_release);
        prewarmFramePending_.store(!startPlaying, std::memory_order_release);
        videoWidth_ = 0;
        videoHeight_ = 0;
        sharedTexWidth_ = 0;
        sharedTexHeight_ = 0;
        hasRenderedFrame_ = false;
        usedDirectPathLast_ = false;
        sharedFrameSrv_.Reset();
        sharedFrameTex_.Reset();

        // Stop prior stream and set audio parameters BEFORE SetSource when reusing an existing MediaEngine.
        mediaEngine_->Pause();
        mediaEngine_->SetMuted(muted ? TRUE : FALSE);
        mediaEngine_->SetVolume(muted ? 0.0 : currentVolume_);
        mediaEngine_->SetLoop(TRUE);
        mediaEngine_->SetAutoPlay(startPlaying ? TRUE : FALSE);

        Bstr bstrUrl(url);
        if (!bstrUrl) {
            if (outError) *outError = L"Out of memory allocating BSTR.";
            return false;
        }

        const HRESULT hr = mediaEngine_->SetSource(bstrUrl.Get());
        if (FAILED(hr)) {
            if (outError) *outError = L"SetSource failed: " + FormatHResult(hr);
            return false;
        }

        if (startPlaying) {
            mediaEngine_->Play();
        } else {
            mediaEngine_->Load();
        }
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
        muted_.store(true, std::memory_order_release);
        fillModeCrop_.store(fillModeCrop, std::memory_order_release);
        prewarmFramePending_.store(false, std::memory_order_release);
        mediaError_.store(false, std::memory_order_release);
        currentVideoPath_ = imagePath;

        if (mediaEngine_) {
            mediaEngine_->SetMuted(TRUE);
            mediaEngine_->SetAutoPlay(FALSE);
            mediaEngine_->Pause();
            mediaEngine_->SetSource(nullptr);
        }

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
    prewarmFramePending_.store(false, std::memory_order_release);

    {
        std::lock_guard lock(engineMutex_);
        currentVideoPath_.clear();
        videoWidth_ = 0;
        videoHeight_ = 0;
        sharedTexWidth_ = 0;
        sharedTexHeight_ = 0;
        hasRenderedFrame_ = false;
        usedDirectPathLast_ = false;
        sharedFrameSrv_.Reset();
        sharedFrameTex_.Reset();
        if (mediaEngine_) {
            mediaEngine_->SetAutoPlay(FALSE);
            mediaEngine_->Pause();
            mediaEngine_->SetSource(nullptr);
        }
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

    {
        std::lock_guard lock(engineMutex_);
        if (mediaEngine_) {
            mediaEngine_->SetAutoPlay(!paused ? TRUE : FALSE);
            if (paused) {
                mediaEngine_->Pause();
            } else {
                prewarmFramePending_.store(false, std::memory_order_release);
                mediaEngine_->Play();
            }
        }
    }

    if (wakeEvent_) {
        ::SetEvent(wakeEvent_);
    }
}

void MediaEnginePlayer::SetMuted(bool muted, double volume) {
    muted_.store(muted, std::memory_order_release);
    std::lock_guard lock(engineMutex_);
    currentVolume_ = std::clamp(volume, 0.0, 1.0);
    if (mediaEngine_) {
        mediaEngine_->SetMuted(muted ? TRUE : FALSE);
        mediaEngine_->SetVolume(muted ? 0.0 : currentVolume_);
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

void MediaEnginePlayer::OnMediaEngineEvent(DWORD event) {
    switch (event) {
        case MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA:
        case MF_MEDIA_ENGINE_EVENT_FORMATCHANGE:
        case MF_MEDIA_ENGINE_EVENT_CANPLAY:
        case MF_MEDIA_ENGINE_EVENT_FIRSTFRAMEREADY:
        case MF_MEDIA_ENGINE_EVENT_PLAYING:
            mediaError_.store(false, std::memory_order_release);
            mediaReady_.store(true, std::memory_order_release);
            if (wakeEvent_) {
                ::SetEvent(wakeEvent_);
            }
            break;
        case MF_MEDIA_ENGINE_EVENT_ERROR:
            mediaReady_.store(false, std::memory_order_release);
            mediaError_.store(true, std::memory_order_release);
            if (wakeEvent_) {
                ::SetEvent(wakeEvent_);
            }
            break;
        default:
            break;
    }
}

MFVideoNormalizedRect MediaEnginePlayer::ComputeCropUvRect(
    UINT videoW,
    UINT videoH,
    UINT targetW,
    UINT targetH) noexcept {

    if (videoW == 0 || videoH == 0 || targetW == 0 || targetH == 0) {
        return MFVideoNormalizedRect{0.0f, 0.0f, 1.0f, 1.0f};
    }

    const double videoAspect = static_cast<double>(videoW) / static_cast<double>(videoH);
    const double targetAspect = static_cast<double>(targetW) / static_cast<double>(targetH);
    if (std::abs(videoAspect - targetAspect) < 1e-4) {
        return MFVideoNormalizedRect{0.0f, 0.0f, 1.0f, 1.0f};
    }

    if (videoAspect > targetAspect) {
        const float visible = static_cast<float>(targetAspect / videoAspect);
        const float margin = (1.0f - visible) * 0.5f;
        return MFVideoNormalizedRect{margin, 0.0f, 1.0f - margin, 1.0f};
    }

    const float visible = static_cast<float>(videoAspect / targetAspect);
    const float margin = (1.0f - visible) * 0.5f;
    return MFVideoNormalizedRect{0.0f, margin, 1.0f, 1.0f - margin};
}

bool MediaEnginePlayer::TryDirectSingleTargetTransferLocked(OutputTarget& target) {
    if (!mediaEngine_ || !target.swapChain || target.width == 0 || target.height == 0) {
        return false;
    }

    ComPtr<ID3D11Texture2D> backBuffer;
    HRESULT hr = target.swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (FAILED(hr) || !backBuffer) {
        if (IsDeviceRemovedHr(hr)) {
            deviceLost_.store(true, std::memory_order_release);
        }
        return false;
    }

    const bool cropMode = fillModeCrop_.load(std::memory_order_acquire);
    const MFVideoNormalizedRect srcRect = cropMode
        ? ComputeCropUvRect(videoWidth_, videoHeight_, target.width, target.height)
        : MFVideoNormalizedRect{0.0f, 0.0f, 1.0f, 1.0f};

    RECT dstRect{0, 0, static_cast<LONG>(target.width), static_cast<LONG>(target.height)};
    if (!cropMode && videoWidth_ > 0 && videoHeight_ > 0) {
        if (target.rtv) {
            static constexpr float kBlack[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            d3dContext_->ClearRenderTargetView(target.rtv.Get(), kBlack);
        }
        const double videoAspect = static_cast<double>(videoWidth_) / static_cast<double>(videoHeight_);
        const double targetAspect = static_cast<double>(target.width) / static_cast<double>(target.height);
        if (videoAspect > targetAspect) {
            const LONG fitH = static_cast<LONG>(std::round(static_cast<double>(target.width) / videoAspect));
            const LONG y0 = (static_cast<LONG>(target.height) - fitH) / 2;
            dstRect = RECT{0, y0, static_cast<LONG>(target.width), y0 + fitH};
        } else if (videoAspect < targetAspect) {
            const LONG fitW = static_cast<LONG>(std::round(static_cast<double>(target.height) * videoAspect));
            const LONG x0 = (static_cast<LONG>(target.width) - fitW) / 2;
            dstRect = RECT{x0, 0, x0 + fitW, static_cast<LONG>(target.height)};
        }
    }

    const MFARGB borderColor{0, 0, 0, 255};
    hr = mediaEngine_->TransferVideoFrame(backBuffer.Get(), &srcRect, &dstRect, &borderColor);
    if (IsDeviceRemovedHr(hr)) {
        deviceLost_.store(true, std::memory_order_release);
        return false;
    }
    if (FAILED(hr)) {
        return false;
    }

    hr = target.swapChain->Present(0, 0);
    if (IsDeviceRemovedHr(hr)) {
        deviceLost_.store(true, std::memory_order_release);
    }
    return true;
}

void MediaEnginePlayer::CaptureFrameAndBlitAllLocked() {
    if (!mediaEngine_ || outputs_.empty()) {
        return;
    }

    DWORD vw = 0;
    DWORD vh = 0;
    if (SUCCEEDED(mediaEngine_->GetNativeVideoSize(&vw, &vh)) && vw > 0 && vh > 0) {
        if (vw != videoWidth_ || vh != videoHeight_) {
            videoWidth_ = vw;
            videoHeight_ = vh;
            sharedFrameSrv_.Reset();
            sharedFrameTex_.Reset();
            sharedTexWidth_ = 0;
            sharedTexHeight_ = 0;
            hasRenderedFrame_ = false;
        }
    }

    // Zero-3D Direct Fast Path: when rendering 1 monitor, write directly into the SwapChain
    // backbuffer without allocating sharedFrameTex_ or invoking the 3D shader pass.
    const bool allowDirectFastPath =
        outputs_.size() == 1 &&
        !outputs_[0].occluded &&
        outputs_[0].swapChain;

    if (allowDirectFastPath) {
        sharedFrameSrv_.Reset();
        sharedFrameTex_.Reset();
        sharedTexWidth_ = 0;
        sharedTexHeight_ = 0;
        hasRenderedFrame_ = false;
        if (TryDirectSingleTargetTransferLocked(outputs_[0])) {
            usedDirectPathLast_ = true;
            return;
        }
    }

    bool anyDrawableSwapChain = false;
    for (auto& target : outputs_) {
        if (target.occluded) {
            continue;
        }
        if (!target.swapChain) {
            static_cast<void>(CreateTargetSwapChainLocked(target));
        }
        if (target.swapChain) {
            anyDrawableSwapChain = true;
        }
    }
    if (!anyDrawableSwapChain) {
        return;
    }

    usedDirectPathLast_ = false;
    if (!EnsureSharedFrameTextureLocked()) {
        return;
    }

    // Transfer decoded video frame ONCE into the scaled VRAM shared texture.
    const MFVideoNormalizedRect fullSrc{0.0f, 0.0f, 1.0f, 1.0f};
    const RECT dstRect{0, 0, static_cast<LONG>(sharedTexWidth_), static_cast<LONG>(sharedTexHeight_)};
    const MFARGB borderColor{0, 0, 0, 255};

    const HRESULT hr = mediaEngine_->TransferVideoFrame(sharedFrameTex_.Get(), &fullSrc, &dstRect, &borderColor);
    if (IsDeviceRemovedHr(hr)) {
        sharedFrameSrv_.Reset();
        sharedFrameTex_.Reset();
        deviceLost_.store(true, std::memory_order_release);
        return;
    }
    if (FAILED(hr)) {
        return;
    }

    hasRenderedFrame_ = true;
    BlitToAllTargetsLocked();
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
    MFVideoNormalizedRect uv{0.0f, 0.0f, 1.0f, 1.0f};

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
    ComInitializer comInit(COINIT_MULTITHREADED);

    LARGE_INTEGER qpcFreq{};
    ::QueryPerformanceFrequency(&qpcFreq);
    LARGE_INTEGER lastFrameQpc{};

    while (!stopRequested_.load(std::memory_order_acquire)) {
        if (deviceLost_.load(std::memory_order_acquire)) {
            if (!RecoverLostDevice()) {
                ::WaitForSingleObject(wakeEvent_, 250);
                continue;
            }
        }

        const bool isPaused = paused_.load(std::memory_order_acquire);
        const bool isStatic = staticImageMode_.load(std::memory_order_acquire);
        const bool isReady = mediaReady_.load(std::memory_order_acquire);
        const bool isErrored = mediaError_.load(std::memory_order_acquire);

        if (isPaused || isStatic || !isReady || isErrored) {
            if (!isStatic && isPaused && prewarmFramePending_.load(std::memory_order_acquire) && isReady && !isErrored) {
                std::lock_guard lock(engineMutex_);
                LONGLONG pts = 0;
                if (mediaEngine_ && mediaEngine_->OnVideoStreamTick(&pts) == S_OK) {
                    CaptureFrameAndBlitAllLocked();
                    prewarmFramePending_.store(false, std::memory_order_release);
                }
            }
            lastFrameQpc.QuadPart = 0;
            ::WaitForSingleObject(wakeEvent_, INFINITE);
            continue;
        }

        // Pre-sleep until shortly before the next 60 FPS frame deadline to avoid 144Hz+ VBlank spin.
        constexpr double kTargetFrameMs = 1000.0 / static_cast<double>(kMaxRenderFps);
        if (lastFrameQpc.QuadPart != 0 && qpcFreq.QuadPart > 0) {
            LARGE_INTEGER preQpc{};
            ::QueryPerformanceCounter(&preQpc);
            const double elapsedMs =
                static_cast<double>(preQpc.QuadPart - lastFrameQpc.QuadPart) * 1000.0 /
                static_cast<double>(qpcFreq.QuadPart);
            if (elapsedMs + 8.0 < kTargetFrameMs) {
                const DWORD sleepMs = static_cast<DWORD>(kTargetFrameMs - elapsedMs - 6.0);
                if (sleepMs > 0) {
                    ::WaitForSingleObject(wakeEvent_, sleepMs);
                    if (stopRequested_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire)) {
                        continue;
                    }
                }
            }
        }

        bool vblankWaited = false;
        if (primaryOutput_) {
            LARGE_INTEGER vbStart{};
            ::QueryPerformanceCounter(&vbStart);
            if (SUCCEEDED(primaryOutput_->WaitForVBlank())) {
                LARGE_INTEGER vbEnd{};
                ::QueryPerformanceCounter(&vbEnd);
                const double vbMs = qpcFreq.QuadPart > 0
                    ? static_cast<double>(vbEnd.QuadPart - vbStart.QuadPart) * 1000.0 /
                      static_cast<double>(qpcFreq.QuadPart)
                    : 0.0;
                // Check with QPC (>= 0.5ms) so 144Hz 6.9ms VBlank isn't misread as <2ms under 15.6ms GetTickCount64.
                vblankWaited = (vbMs >= 0.5);
            }
        }
        if (!vblankWaited) {
            ::WaitForSingleObject(wakeEvent_, 16);
        }

        if (stopRequested_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire)) {
            continue;
        }

        // VBlank-aligned 60 FPS cap skips redundant MF/GPU ticks on high-refresh displays.
        LARGE_INTEGER nowQpc{};
        if (qpcFreq.QuadPart > 0) {
            ::QueryPerformanceCounter(&nowQpc);
            if (lastFrameQpc.QuadPart != 0) {
                const double elapsedMs =
                    static_cast<double>(nowQpc.QuadPart - lastFrameQpc.QuadPart) * 1000.0 /
                    static_cast<double>(qpcFreq.QuadPart);
                if (elapsedMs < (kTargetFrameMs - 4.0)) {
                    continue;
                }
            }
        }

        std::lock_guard lock(engineMutex_);
        if (!mediaEngine_ || outputs_.empty()) {
            continue;
        }

        LONGLONG pts = 0;
        const HRESULT tickHr = mediaEngine_->OnVideoStreamTick(&pts);
        if (tickHr == S_OK) {
            CaptureFrameAndBlitAllLocked();
            if (nowQpc.QuadPart == 0 && qpcFreq.QuadPart > 0) {
                ::QueryPerformanceCounter(&nowQpc);
            }
            lastFrameQpc = nowQpc;
        } else if (mediaEngine_->IsEnded()) {
            mediaEngine_->SetCurrentTime(0.0);
            mediaEngine_->Play();
            lastFrameQpc.QuadPart = 0;
        }
    }
}

}  // namespace velodesk
