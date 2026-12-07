#pragma once

#include "common/config_manager.h"

#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfmediaengine.h>
#include <wrl/client.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace velodesk {

struct OutputTargetDesc {
    std::wstring monitorKey;
    HWND hwnd = nullptr;
    UINT width = 0;
    UINT height = 0;
    RECT monitorRect{};
    bool occluded = false;
};

/**
 * @brief Hardware-accelerated D3D11 + IMFMediaEngine playback engine supporting:
 *        - Automatic hardware-tier detection (Eco / Balanced / Quality),
 *        - Adaptive VRAM texture scaling (720p Eco / monitor-capped Balanced / native Quality),
 *        - Zero-3D direct SwapChain fast path for single-monitor playback,
 *        - VBlank-aligned FPS pacing (24 FPS Eco, 30 FPS Balanced, native VBlank Quality),
 *        - Shared VRAM blit across 1..N per-monitor IDXGISwapChain1 outputs,
 *        - Selective per-monitor occlusion skip & zero-GPU/CPU sleep when paused.
 */
class MediaEnginePlayer final {
public:
    MediaEnginePlayer();
    ~MediaEnginePlayer();

    MediaEnginePlayer(const MediaEnginePlayer&) = delete;
    MediaEnginePlayer& operator=(const MediaEnginePlayer&) = delete;

    [[nodiscard]] static PerformanceProfile ResolveEffectiveProfile(PerformanceProfile requested) noexcept;

    [[nodiscard]] bool Initialize(
        PerformanceProfile effectiveProfile,
        std::wstring* outError = nullptr);
    void Shutdown();

    void SetPerformanceProfile(PerformanceProfile effectiveProfile);

    [[nodiscard]] bool SyncOutputs(
        const std::vector<OutputTargetDesc>& desiredOutputs,
        const RECT& virtualBounds,
        bool spanMode);

    void UpdateOutputOcclusion(const std::vector<std::wstring>& occludedKeys, bool allPaused);

    [[nodiscard]] bool LoadSource(
        const std::wstring& videoPath,
        bool muted,
        double volume,
        bool fillModeCrop,
        bool startPlaying,
        std::wstring* outError = nullptr);

    void ClearSource();

    void SetPaused(bool paused);
    void SetMuted(bool muted, double volume);
    void SetFillModeCrop(bool crop);

    [[nodiscard]] bool IsPaused() const noexcept { return paused_.load(std::memory_order_acquire); }
    [[nodiscard]] bool IsReady() const noexcept { return mediaReady_.load(std::memory_order_acquire); }
    [[nodiscard]] bool HasError() const noexcept { return mediaError_.load(std::memory_order_acquire); }
    [[nodiscard]] bool IsMuted() const noexcept { return muted_.load(std::memory_order_acquire); }
    [[nodiscard]] std::wstring CurrentSourcePath() const;

    void OnMediaEngineEvent(DWORD event);

private:
    struct OutputTarget {
        std::wstring monitorKey;
        HWND hwnd = nullptr;
        UINT width = 0;
        UINT height = 0;
        RECT monitorRect{};
        bool occluded = false;
        Microsoft::WRL::ComPtr<IDXGISwapChain1> swapChain;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
    };

    [[nodiscard]] bool CreateD3DDeviceAndPipeline(std::wstring* outError);
    [[nodiscard]] bool CreateMediaEngine(std::wstring* outError);
    void ComputeDesiredSharedTextureSizeLocked(UINT& outW, UINT& outH) const noexcept;
    [[nodiscard]] bool EnsureSharedFrameTextureLocked();
    [[nodiscard]] bool CreateTargetSwapChainLocked(OutputTarget& target);
    [[nodiscard]] bool RecoverLostDevice();
    void RenderThreadMain();
    void CaptureFrameAndBlitAllLocked();
    [[nodiscard]] bool TryDirectSingleTargetTransferLocked(OutputTarget& target);
    void BlitToAllTargetsLocked();
    void BlitToSingleTargetLocked(OutputTarget& target);
    [[nodiscard]] static MFVideoNormalizedRect ComputeCropUvRect(
        UINT videoW,
        UINT videoH,
        UINT targetW,
        UINT targetH) noexcept;

    std::wstring currentVideoPath_;
    RECT virtualBounds_{};
    bool spanMode_ = false;
    UINT videoWidth_ = 0;
    UINT videoHeight_ = 0;
    UINT sharedTexWidth_ = 0;
    UINT sharedTexHeight_ = 0;
    UINT resetToken_ = 0;
    bool hasRenderedFrame_ = false;
    bool usedDirectPathLast_ = false;

    Microsoft::WRL::ComPtr<ID3D11Device> d3dDevice_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3dContext_;
    Microsoft::WRL::ComPtr<ID3D11Multithread> d3dMultithread_;
    Microsoft::WRL::ComPtr<IDXGIFactory2> dxgiFactory_;
    Microsoft::WRL::ComPtr<IDXGIOutput> primaryOutput_;

    Microsoft::WRL::ComPtr<ID3D11VertexShader> blitVS_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> blitPS_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> blitCB_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> linearSampler_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterizerState_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> sharedFrameTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> sharedFrameSrv_;

    std::vector<OutputTarget> outputs_;

    Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> dxgiDeviceManager_;
    Microsoft::WRL::ComPtr<IMFMediaEngine> mediaEngine_;
    Microsoft::WRL::ComPtr<IMFMediaEngineNotify> notifyCallback_;

    HANDLE wakeEvent_ = nullptr;
    std::jthread renderThread_;
    mutable std::mutex engineMutex_;

    double currentVolume_ = 0.50;

    std::atomic<PerformanceProfile> effectiveProfile_{PerformanceProfile::Balanced};
    std::atomic<uint32_t> targetFps_{30};
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> paused_{false};
    std::atomic<bool> prewarmFramePending_{false};
    std::atomic<bool> mediaReady_{false};
    std::atomic<bool> mediaError_{false};
    std::atomic<bool> muted_{true};
    std::atomic<bool> fillModeCrop_{true};
    std::atomic<bool> deviceLost_{false};
};

}  // namespace velodesk
