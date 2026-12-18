#include "engine/frame_extractor.h"
#include "common/crash_guard.h"
#include "common/win_helpers.h"

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wincodec.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.System.UserProfile.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace velodesk {
namespace {

std::atomic<uint64_t> g_wallpaperApplySeq{0};
auto* const g_wallpaperApplyMutex = new std::mutex();

struct MfScopeGuard final {
    bool ok = false;
    MfScopeGuard() noexcept {
        ok = SUCCEEDED(::MFStartup(MF_VERSION, MFSTARTUP_LITE));
    }
    ~MfScopeGuard() {
        if (ok) ::MFShutdown();
    }
};

struct BufferLock2DGuard final {
    ComPtr<IMF2DBuffer> buf2d;
    bool locked = false;
    ~BufferLock2DGuard() {
        if (locked && buf2d) buf2d->Unlock2D();
    }
};

struct BufferLock1DGuard final {
    ComPtr<IMFMediaBuffer> buf1d;
    bool locked = false;
    ~BufferLock1DGuard() {
        if (locked && buf1d) buf1d->Unlock();
    }
};

struct WinRtApartmentGuard final {
    bool initialized = false;
    std::wstring error;
    WinRtApartmentGuard() noexcept {
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            initialized = true;
        } catch (const winrt::hresult_error& e) {
            error = L"WinRT init_apartment: " + FormatHResult(static_cast<HRESULT>(e.code()));
            if (!e.message().empty()) {
                error += L" (";
                error += e.message().c_str();
                error += L")";
            }
        } catch (...) {
            error = L"WinRT init_apartment failed.";
        }
    }
    ~WinRtApartmentGuard() {
        if (initialized) {
            winrt::uninit_apartment();
        }
    }
};

[[nodiscard]] bool QueryVideoDimensions(
    IMFSourceReader* reader,
    UINT32& outW,
    UINT32& outH,
    LONG& outStride,
    std::wstring* outError) {

    ComPtr<IMFMediaType> type;
    HRESULT hr = reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &type);
    if (FAILED(hr)) {
        if (outError) *outError = L"GetCurrentMediaType failed: " + FormatHResult(hr);
        return false;
    }

    hr = ::MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &outW, &outH);
    if (FAILED(hr) || outW == 0 || outH == 0) {
        if (outError) *outError = L"Invalid video frame dimensions: " + FormatHResult(hr);
        return false;
    }

    UINT32 rawStride = 0;
    if (SUCCEEDED(type->GetUINT32(MF_MT_DEFAULT_STRIDE, &rawStride)) && rawStride != 0) {
        outStride = static_cast<LONG>(rawStride);
    } else {
        LONG computed = 0;
        if (SUCCEEDED(::MFGetStrideForBitmapInfoHeader(MFVideoFormat_RGB32.Data1, outW, &computed)) && computed != 0) {
            outStride = computed;
        } else {
            outStride = static_cast<LONG>(outW * 4);
        }
    }
    return true;
}

[[nodiscard]] WICBitmapTransformOptions QueryExifTransform(IWICBitmapFrameDecode* frame) noexcept {
    ComPtr<IWICMetadataQueryReader> metaReader;
    if (FAILED(frame->GetMetadataQueryReader(&metaReader)) || !metaReader) {
        return WICBitmapTransformRotate0;
    }

    PROPVARIANT pv{};
    ::PropVariantInit(&pv);
    HRESULT hr = metaReader->GetMetadataByName(L"System.Photo.Orientation", &pv);
    if (FAILED(hr)) {
        ::PropVariantClear(&pv);
        hr = metaReader->GetMetadataByName(L"/app1/ifd/{ushort=274}", &pv);
    }

    USHORT orientation = 1;
    if (SUCCEEDED(hr)) {
        if (pv.vt == VT_UI2) orientation = pv.uiVal;
        else if (pv.vt == VT_UI4) orientation = static_cast<USHORT>(pv.ulVal);
    }
    ::PropVariantClear(&pv);

    switch (orientation) {
        case 2: return WICBitmapTransformFlipHorizontal;
        case 3: return WICBitmapTransformRotate180;
        case 4: return WICBitmapTransformFlipVertical;
        case 6: return WICBitmapTransformRotate90;
        case 8: return WICBitmapTransformRotate270;
        default: return WICBitmapTransformRotate0;
    }
}

[[nodiscard]] bool EncodeWicSourceToJpeg(
    IWICImagingFactory* wicFactory,
    IWICBitmapSource* source,
    const std::wstring& outputJpegPath,
    UINT maxWidth,
    float jpegQuality,
    std::wstring* outError) {

    if (!wicFactory || !source) {
        return false;
    }

    UINT origW = 0;
    UINT origH = 0;
    HRESULT hr = source->GetSize(&origW, &origH);
    if (FAILED(hr) || origW == 0 || origH == 0) {
        if (outError) *outError = L"Invalid WIC source dimensions: " + FormatHResult(hr);
        return false;
    }

    ComPtr<IWICBitmapSource> finalSource = source;
    UINT finalW = origW;
    UINT finalH = origH;

    if (maxWidth > 0 && origW > maxWidth) {
        finalW = maxWidth;
        finalH = std::max(1u, static_cast<UINT>((static_cast<uint64_t>(origH) * finalW) / origW));
        ComPtr<IWICBitmapScaler> scaler;
        hr = wicFactory->CreateBitmapScaler(&scaler);
        if (SUCCEEDED(hr)) {
            hr = scaler->Initialize(source, finalW, finalH, WICBitmapInterpolationModeFant);
        }
        if (FAILED(hr)) {
            if (outError) *outError = L"IWICBitmapScaler failed: " + FormatHResult(hr);
            return false;
        }
        finalSource = scaler;
    }

    const std::filesystem::path outPath(outputJpegPath);
    if (outPath.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(outPath.parent_path(), ec);
    }
    const std::filesystem::path tmpPath = outPath.wstring() + L".tmp";

    {
        ComPtr<IWICStream> stream;
        hr = wicFactory->CreateStream(&stream);
        if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(tmpPath.c_str(), GENERIC_WRITE);
        if (FAILED(hr)) {
            if (outError) *outError = L"IWICStream failed: " + FormatHResult(hr);
            return false;
        }

        ComPtr<IWICBitmapEncoder> encoder;
        hr = wicFactory->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &encoder);
        if (SUCCEEDED(hr)) hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
        if (FAILED(hr)) {
            if (outError) *outError = L"IWICBitmapEncoder failed: " + FormatHResult(hr);
            return false;
        }

        ComPtr<IWICBitmapFrameEncode> frame;
        ComPtr<IPropertyBag2> bag;
        hr = encoder->CreateNewFrame(&frame, &bag);
        if (FAILED(hr)) {
            if (outError) *outError = L"CreateNewFrame failed: " + FormatHResult(hr);
            return false;
        }

        if (bag) {
            PROPBAG2 opt{};
            opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
            VARIANT val{};
            ::VariantInit(&val);
            val.vt = VT_R4;
            val.fltVal = std::clamp(jpegQuality, 0.1f, 1.0f);
            bag->Write(1, &opt, &val);
            ::VariantClear(&val);
        }

        hr = frame->Initialize(bag.Get());
        if (SUCCEEDED(hr)) hr = frame->SetSize(finalW, finalH);
        if (SUCCEEDED(hr)) {
            WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGR;
            hr = frame->SetPixelFormat(&fmt);
        }
        // Always use WriteSource so WIC converts 32bppBGR -> negotiated JPEG 24bppBGR (WritePixels would corrupt stride/color).
        if (SUCCEEDED(hr)) hr = frame->WriteSource(finalSource.Get(), nullptr);
        if (SUCCEEDED(hr)) hr = frame->Commit();
        if (SUCCEEDED(hr)) hr = encoder->Commit();
        if (FAILED(hr)) {
            ::DeleteFileW(tmpPath.c_str());
            if (outError) *outError = L"WIC JPEG commit failed: " + FormatHResult(hr);
            return false;
        }
    }

    if (!::MoveFileExW(tmpPath.c_str(), outPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD err = ::GetLastError();
        ::DeleteFileW(tmpPath.c_str());
        if (outError) *outError = L"MoveFileExW failed: " + FormatHResult(HRESULT_FROM_WIN32(err));
        return false;
    }

    return true;
}

}  // namespace

bool ExtractFirstFrameToJpeg(
    const std::wstring& videoPath,
    const std::wstring& outputJpegPath,
    UINT maxWidth,
    float jpegQuality,
    std::wstring* outError) {

    std::error_code ec;
    if (!std::filesystem::exists(videoPath, ec)) {
        if (outError) *outError = L"Video file not found: " + videoPath;
        return false;
    }

    ComInitializer comInit(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (!comInit) {
        if (outError) *outError = L"CoInitializeEx failed: " + FormatHResult(comInit.result());
        return false;
    }

    MfScopeGuard mfScope;
    if (!mfScope.ok) {
        if (outError) *outError = L"MFStartup failed.";
        return false;
    }

    ComPtr<IMFAttributes> attrs;
    HRESULT hr = ::MFCreateAttributes(&attrs, 1);
    if (SUCCEEDED(hr)) {
        hr = attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    }
    if (FAILED(hr)) {
        if (outError) *outError = L"MFCreateAttributes failed: " + FormatHResult(hr);
        return false;
    }

    ComPtr<IMFSourceReader> reader;
    DWORD sehCode = 0;
    if (!RunWithSehGuard([&]() noexcept {
            hr = ::MFCreateSourceReaderFromURL(videoPath.c_str(), attrs.Get(), reader.GetAddressOf());
        }, &sehCode)) {
        LogNonFatalDiagnostic(L"MF_THUMB_OPEN", L"Decoder fault while opening video");
        if (outError) *outError = L"Video decoder crashed while opening file.";
        return false;
    }
    if (FAILED(hr)) {
        if (outError) *outError = L"MFCreateSourceReaderFromURL failed: " + FormatHResult(hr);
        return false;
    }

    hr = reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    if (SUCCEEDED(hr)) {
        hr = reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE);
    }
    if (FAILED(hr)) {
        if (outError) *outError = L"Failed to select video stream: " + FormatHResult(hr);
        return false;
    }

    ComPtr<IMFMediaType> rgbType;
    hr = ::MFCreateMediaType(&rgbType);
    if (SUCCEEDED(hr)) hr = rgbType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = rgbType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    if (SUCCEEDED(hr)) {
        hr = reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, rgbType.Get());
    }
    if (FAILED(hr)) {
        if (outError) *outError = L"Failed to negotiate MFVideoFormat_RGB32: " + FormatHResult(hr);
        return false;
    }

    UINT32 width = 0;
    UINT32 height = 0;
    LONG defaultStride = 0;
    if (!QueryVideoDimensions(reader.Get(), width, height, defaultStride, outError)) {
        return false;
    }

    PropVariant zeroPos;
    zeroPos.SetInt64(0);
    hr = reader->SetCurrentPosition(GUID_NULL, zeroPos.Get());
    if (FAILED(hr)) {
        if (outError) *outError = L"SetCurrentPosition(0) failed: " + FormatHResult(hr);
        return false;
    }

    ComPtr<IMFSample> sample;
    for (int i = 0; i < 32; ++i) {
        DWORD streamIdx = 0;
        DWORD flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> candidate;
        DWORD sampleSeh = 0;
        if (!RunWithSehGuard([&]() noexcept {
                hr = reader->ReadSample(
                    static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, &streamIdx, &flags, &ts, candidate.GetAddressOf());
            }, &sampleSeh)) {
            LogNonFatalDiagnostic(L"MF_THUMB_READ", L"Decoder fault while decoding preview frame");
            if (outError) *outError = L"Video decoder crashed while reading frame.";
            return false;
        }
        if (FAILED(hr)) {
            if (outError) *outError = L"ReadSample failed: " + FormatHResult(hr);
            return false;
        }
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            if (!QueryVideoDimensions(reader.Get(), width, height, defaultStride, outError)) {
                return false;
            }
        }
        if (candidate) {
            sample = std::move(candidate);
            break;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            break;
        }
    }

    if (!sample) {
        if (outError) *outError = L"No video frame decoded at 00:00.000.";
        return false;
    }

    ComPtr<IMFMediaBuffer> buf;
    hr = sample->ConvertToContiguousBuffer(&buf);
    if (FAILED(hr)) {
        if (outError) *outError = L"ConvertToContiguousBuffer failed: " + FormatHResult(hr);
        return false;
    }

    BYTE* topScanline = nullptr;
    LONG signedPitch = defaultStride;
    DWORD flatLen = 0;
    BufferLock2DGuard lock2d;
    BufferLock1DGuard lock1d;

    if (SUCCEEDED(buf.As(&lock2d.buf2d)) && SUCCEEDED(lock2d.buf2d->Lock2D(&topScanline, &signedPitch))) {
        lock2d.locked = true;
    } else {
        BYTE* rawData = nullptr;
        hr = buf->Lock(&rawData, nullptr, &flatLen);
        if (FAILED(hr) || !rawData) {
            if (outError) *outError = L"IMFMediaBuffer::Lock failed: " + FormatHResult(hr);
            return false;
        }
        lock1d.buf1d = buf;
        lock1d.locked = true;
        topScanline = rawData;
        signedPitch = defaultStride;
    }

    const UINT rowBytes = width * 4;
    const UINT absPitch = static_cast<UINT>(signedPitch >= 0 ? signedPitch : -signedPitch);
    if (absPitch < rowBytes || (lock1d.locked && flatLen < absPitch * height)) {
        if (outError) *outError = L"Decoded frame buffer size mismatch.";
        return false;
    }

    std::vector<BYTE> topDownScratch;
    BYTE* writePtr = topScanline;
    UINT writeStride = absPitch;

    if (signedPitch < 0) {
        topDownScratch.resize(static_cast<size_t>(rowBytes) * height);
        for (UINT y = 0; y < height; ++y) {
            const BYTE* srcRow = lock2d.locked
                ? (topScanline + static_cast<std::ptrdiff_t>(y) * signedPitch)
                : (topScanline + static_cast<size_t>(height - 1 - y) * absPitch);
            std::memcpy(topDownScratch.data() + static_cast<size_t>(y) * rowBytes, srcRow, rowBytes);
        }
        writePtr = topDownScratch.data();
        writeStride = rowBytes;
    }

    ComPtr<IWICImagingFactory> wicFactory;
    hr = ::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wicFactory));
    if (FAILED(hr)) {
        if (outError) *outError = L"CoCreateInstance(CLSID_WICImagingFactory) failed: " + FormatHResult(hr);
        return false;
    }

    ComPtr<IWICBitmap> srcBmp;
    hr = wicFactory->CreateBitmapFromMemory(
        width,
        height,
        GUID_WICPixelFormat32bppBGR,
        writeStride,
        writeStride * height,
        writePtr,
        &srcBmp);
    if (FAILED(hr)) {
        if (outError) *outError = L"CreateBitmapFromMemory failed: " + FormatHResult(hr);
        return false;
    }

    return EncodeWicSourceToJpeg(wicFactory.Get(), srcBmp.Get(), outputJpegPath, maxWidth, jpegQuality, outError);
}

[[nodiscard]] bool DecodeOrientedStillWic(
    IWICImagingFactory* wicFactory,
    const std::wstring& stillImagePath,
    UINT maxWidth,
    const WICPixelFormatGUID& targetFormat,
    ComPtr<IWICBitmapSource>& outSource,
    UINT& outWidth,
    UINT& outHeight,
    std::wstring* outError) {

    std::error_code ec;
    if (!std::filesystem::exists(stillImagePath, ec)) {
        if (outError) *outError = L"Still image not found: " + stillImagePath;
        return false;
    }

    ComPtr<IWICBitmapDecoder> decoder;
    HRESULT hr = E_FAIL;
    DWORD sehCode = 0;
    if (!RunWithSehGuard([&]() noexcept {
            hr = wicFactory->CreateDecoderFromFilename(
                stillImagePath.c_str(),
                nullptr,
                GENERIC_READ,
                WICDecodeMetadataCacheOnLoad,
                decoder.GetAddressOf());
        }, &sehCode)) {
        LogNonFatalDiagnostic(L"WIC_DECODE", L"Codec fault opening still image");
        if (outError) *outError = L"Image codec crashed while opening file.";
        return false;
    }
    if (FAILED(hr)) {
        if (outError) *outError = L"WIC CreateDecoderFromFilename failed: " + FormatHResult(hr);
        return false;
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    if (!RunWithSehGuard([&]() noexcept {
            hr = decoder->GetFrame(0, frame.GetAddressOf());
        }, &sehCode)) {
        LogNonFatalDiagnostic(L"WIC_FRAME", L"Codec fault reading still image frame");
        if (outError) *outError = L"Image codec crashed while reading frame.";
        return false;
    }
    if (FAILED(hr)) {
        if (outError) *outError = L"WIC GetFrame failed: " + FormatHResult(hr);
        return false;
    }

    ComPtr<IWICBitmapSource> orientedSource = frame;
    const WICBitmapTransformOptions exifTransform = QueryExifTransform(frame.Get());
    if (exifTransform != WICBitmapTransformRotate0) {
        ComPtr<IWICBitmapFlipRotator> rotator;
        if (SUCCEEDED(wicFactory->CreateBitmapFlipRotator(&rotator)) &&
            SUCCEEDED(rotator->Initialize(frame.Get(), exifTransform))) {
            orientedSource = rotator;
        }
    }

    UINT origW = 0;
    UINT origH = 0;
    hr = orientedSource->GetSize(&origW, &origH);
    if (FAILED(hr) || origW == 0 || origH == 0) {
        if (outError) *outError = L"Invalid WIC source dimensions: " + FormatHResult(hr);
        return false;
    }

    ComPtr<IWICFormatConverter> converter;
    hr = wicFactory->CreateFormatConverter(&converter);
    if (SUCCEEDED(hr)) {
        hr = converter->Initialize(
            orientedSource.Get(),
            targetFormat,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0,
            WICBitmapPaletteTypeCustom);
    }
    if (FAILED(hr)) {
        if (outError) *outError = L"WIC format conversion failed: " + FormatHResult(hr);
        return false;
    }

    outWidth = origW;
    outHeight = origH;
    outSource = converter;

    if (maxWidth > 0 && origW > maxWidth) {
        const UINT scaledW = maxWidth;
        const UINT scaledH = std::max(1u, static_cast<UINT>((static_cast<uint64_t>(origH) * scaledW) / origW));
        ComPtr<IWICBitmapScaler> scaler;
        if (SUCCEEDED(wicFactory->CreateBitmapScaler(&scaler)) &&
            SUCCEEDED(scaler->Initialize(converter.Get(), scaledW, scaledH, WICBitmapInterpolationModeFant))) {
            outWidth = scaledW;
            outHeight = scaledH;
            outSource = scaler;
        }
    }
    return true;
}

bool DecodeStillImageBgra(
    const std::wstring& stillImagePath,
    UINT maxWidth,
    UINT& outWidth,
    UINT& outHeight,
    std::vector<uint8_t>& outPixels,
    std::wstring* outError) {

    ComInitializer comInit(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (!comInit) {
        if (outError) *outError = L"CoInitializeEx failed: " + FormatHResult(comInit.result());
        return false;
    }

    ComPtr<IWICImagingFactory> wicFactory;
    HRESULT hr = ::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wicFactory));
    if (FAILED(hr)) {
        if (outError) *outError = L"CoCreateInstance(CLSID_WICImagingFactory) failed: " + FormatHResult(hr);
        return false;
    }

    ComPtr<IWICBitmapSource> src;
    if (!DecodeOrientedStillWic(
            wicFactory.Get(), stillImagePath, maxWidth, GUID_WICPixelFormat32bppBGRA, src, outWidth, outHeight, outError)) {
        return false;
    }

    const uint64_t pixelCount = static_cast<uint64_t>(outWidth) * static_cast<uint64_t>(outHeight);
    if (outWidth == 0 || outHeight == 0 || pixelCount > 64ULL * 1024ULL * 1024ULL) {
        if (outError) *outError = L"Image dimensions exceed safe memory limit.";
        return false;
    }
    const UINT stride = outWidth * 4;
    outPixels.resize(static_cast<size_t>(pixelCount) * 4);
    DWORD sehCode = 0;
    if (!RunWithSehGuard([&]() noexcept {
            hr = src->CopyPixels(nullptr, stride, static_cast<UINT>(outPixels.size()), outPixels.data());
        }, &sehCode)) {
        outPixels.clear();
        LogNonFatalDiagnostic(L"WIC_PIXELS", L"Codec fault copying still image pixels");
        if (outError) *outError = L"Image codec crashed while decoding pixels.";
        return false;
    }
    if (FAILED(hr)) {
        outPixels.clear();
        if (outError) *outError = L"CopyPixels failed: " + FormatHResult(hr);
        return false;
    }
    return true;
}

bool ExtractStillImageToJpeg(
    const std::wstring& stillImagePath,
    const std::wstring& outputJpegPath,
    UINT maxWidth,
    float jpegQuality,
    std::wstring* outError) {

    ComInitializer comInit(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (!comInit) {
        if (outError) *outError = L"CoInitializeEx failed: " + FormatHResult(comInit.result());
        return false;
    }

    ComPtr<IWICImagingFactory> wicFactory;
    HRESULT hr = ::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wicFactory));
    if (FAILED(hr)) {
        if (outError) *outError = L"CoCreateInstance(CLSID_WICImagingFactory) failed: " + FormatHResult(hr);
        return false;
    }

    ComPtr<IWICBitmapSource> src;
    UINT w = 0;
    UINT h = 0;
    if (!DecodeOrientedStillWic(
            wicFactory.Get(), stillImagePath, maxWidth, GUID_WICPixelFormat32bppBGR, src, w, h, outError)) {
        return false;
    }

    // maxWidth already applied during DecodeOrientedStillWic, so pass 0 to EncodeWicSourceToJpeg.
    return EncodeWicSourceToJpeg(wicFactory.Get(), src.Get(), outputJpegPath, 0, jpegQuality, outError);
}

bool ExtractWallpaperPreviewToJpeg(
    const std::wstring& stillImagePath,
    const std::wstring& videoPath,
    const std::wstring& outputJpegPath,
    UINT maxWidth,
    float jpegQuality,
    std::wstring* outError) {

    std::wstring stillErr;
    std::error_code ec;
    if (!stillImagePath.empty() && std::filesystem::exists(stillImagePath, ec)) {
        if (ExtractStillImageToJpeg(stillImagePath, outputJpegPath, maxWidth, jpegQuality, &stillErr)) {
            return true;
        }
        // Automatic fallback if system lacks HEIF/HEIC WIC codec -> decode frame 00:00.000 from .MOV.
    }
    if (videoPath.empty()) {
        if (outError) {
            *outError = stillErr.empty() ? (L"Still image not found: " + stillImagePath) : std::move(stillErr);
        }
        return false;
    }

    return ExtractFirstFrameToJpeg(videoPath, outputJpegPath, maxWidth, jpegQuality, outError);
}

bool ProbeWallpaperMetadata(
    const std::wstring& stillImagePath,
    const std::wstring& videoPath,
    WallpaperMediaMetadata& outMeta) {

    outMeta = WallpaperMediaMetadata{};
    std::error_code ec;
    const std::wstring& primaryPath = !videoPath.empty() ? videoPath : stillImagePath;
    if (primaryPath.empty() || !std::filesystem::exists(primaryPath, ec)) {
        return false;
    }

    const uint64_t fsize = std::filesystem::file_size(primaryPath, ec);
    if (!ec) {
        outMeta.fileSizeBytes = fsize;
    }

    ComInitializer comInit(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (!comInit) {
        return outMeta.fileSizeBytes > 0;
    }

    if (videoPath.empty()) {
        ComPtr<IWICImagingFactory> wicFactory;
        if (FAILED(::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wicFactory)))) {
            return outMeta.fileSizeBytes > 0;
        }
        ComPtr<IWICBitmapDecoder> decoder;
        ComPtr<IWICBitmapFrameDecode> frame;
        UINT w = 0, h = 0;
        if (SUCCEEDED(wicFactory->CreateDecoderFromFilename(
                stillImagePath.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder)) &&
            SUCCEEDED(decoder->GetFrame(0, &frame)) &&
            SUCCEEDED(frame->GetSize(&w, &h)) && w > 0 && h > 0) {
            const WICBitmapTransformOptions xform = QueryExifTransform(frame.Get());
            if (xform == WICBitmapTransformRotate90 || xform == WICBitmapTransformRotate270) {
                std::swap(w, h);
            }
            outMeta.width = w;
            outMeta.height = h;
            return true;
        }
        return outMeta.fileSizeBytes > 0;
    }

    MfScopeGuard mfScope;
    if (!mfScope.ok) {
        return outMeta.fileSizeBytes > 0;
    }

    ComPtr<IMFSourceReader> reader;
    if (FAILED(::MFCreateSourceReaderFromURL(videoPath.c_str(), nullptr, &reader)) || !reader) {
        return outMeta.fileSizeBytes > 0;
    }
    ComPtr<IMFMediaType> nativeType;
    if (FAILED(reader->GetNativeMediaType(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, &nativeType)) || !nativeType) {
        return outMeta.fileSizeBytes > 0;
    }

    UINT32 w = 0, h = 0;
    if (SUCCEEDED(::MFGetAttributeSize(nativeType.Get(), MF_MT_FRAME_SIZE, &w, &h)) && w > 0 && h > 0) {
        outMeta.width = w;
        outMeta.height = h;
    }
    UINT32 fpsNum = 0, fpsDen = 0;
    if (SUCCEEDED(::MFGetAttributeRatio(nativeType.Get(), MF_MT_FRAME_RATE, &fpsNum, &fpsDen)) &&
        fpsNum > 0 && fpsDen > 0) {
        const uint32_t rounded = static_cast<uint32_t>((static_cast<uint64_t>(fpsNum) + fpsDen / 2) / fpsDen);
        if (rounded > 0 && rounded <= 480) {
            outMeta.fps = rounded;
        }
    }
    return outMeta.width > 0 || outMeta.fileSizeBytes > 0;
}

uint32_t ExtractDominantAccentColorRgb(
    const uint8_t* bgraPixels,
    UINT width,
    UINT height,
    UINT strideBytes) noexcept {

    constexpr uint32_t kFallbackRgb = 0x0EA5E9;
    if (!bgraPixels || width == 0 || height == 0 || strideBytes < width * 4) {
        return kFallbackRgb;
    }

    struct HueBucket {
        double rSum = 0.0;
        double gSum = 0.0;
        double bSum = 0.0;
        double weight = 0.0;
    };
    HueBucket buckets[12]{};
    double totalWeight = 0.0;
    size_t sampleCount = 0;

    const UINT stepX = std::max(1u, width / 48u);
    const UINT stepY = std::max(1u, height / 27u);
    for (UINT y = stepY / 2; y < height; y += stepY) {
        const uint8_t* row = bgraPixels + static_cast<size_t>(y) * strideBytes;
        for (UINT x = stepX / 2; x < width; x += stepX) {
            ++sampleCount;
            const uint8_t* px = row + static_cast<size_t>(x) * 4;
            const uint8_t a = px[3];
            if (a < 16) continue;

            const auto unpremul = [a](uint8_t c) -> float {
                if (a == 255) return static_cast<float>(c);
                return std::min(255.0f, static_cast<float>(c) * 255.0f / static_cast<float>(a));
            };
            const float b = unpremul(px[0]);
            const float g = unpremul(px[1]);
            const float r = unpremul(px[2]);

            const float maxC = std::max({r, g, b});
            const float minC = std::min({r, g, b});
            const float delta = maxC - minC;
            if (maxC < 38.0f || delta < 28.0f) continue;

            const float sat = delta / maxC;
            const float val = maxC / 255.0f;
            float hue = 0.0f;
            if (maxC == r) {
                hue = 60.0f * ((g - b) / delta + (g < b ? 6.0f : 0.0f));
            } else if (maxC == g) {
                hue = 60.0f * ((b - r) / delta + 2.0f);
            } else {
                hue = 60.0f * ((r - g) / delta + 4.0f);
            }
            const int bucketIdx = std::clamp(static_cast<int>(hue / 30.0f), 0, 11);
            const double w = static_cast<double>(sat * sat * (0.4f + 0.6f * val));
            buckets[bucketIdx].rSum += r * w;
            buckets[bucketIdx].gSum += g * w;
            buckets[bucketIdx].bSum += b * w;
            buckets[bucketIdx].weight += w;
            totalWeight += w;
        }
    }

    if (sampleCount == 0 || totalWeight < static_cast<double>(sampleCount) * 0.03) {
        return kFallbackRgb;
    }

    const HueBucket* best = &buckets[0];
    for (int i = 1; i < 12; ++i) {
        if (buckets[i].weight > best->weight) {
            best = &buckets[i];
        }
    }
    if (best->weight <= 0.0) {
        return kFallbackRgb;
    }

    double r = best->rSum / best->weight;
    double g = best->gSum / best->weight;
    double b = best->bSum / best->weight;
    const double peak = std::max({r, g, b});
    if (peak > 1.0 && peak < 156.0) {
        // Lift dark accents cleanly so badges and primary CTAs stay crisp against #121214.
        const double lift = 156.0 / peak;
        r = std::min(255.0, r * lift);
        g = std::min(255.0, g * lift);
        b = std::min(255.0, b * lift);
    }

    const uint32_t ri = static_cast<uint32_t>(std::clamp(std::lround(r), 0L, 255L));
    const uint32_t gi = static_cast<uint32_t>(std::clamp(std::lround(g), 0L, 255L));
    const uint32_t bi = static_cast<uint32_t>(std::clamp(std::lround(b), 0L, 255L));
    return (ri << 16) | (gi << 8) | bi;
}

namespace {

[[nodiscard]] std::wstring NormalizeAbsPath(const std::wstring& path) {
    if (path.empty()) return {};
    std::error_code ec;
    std::filesystem::path p = std::filesystem::absolute(path, ec);
    p.make_preferred();
    return p.empty() ? path : p.wstring();
}

void PostLockSyncResult(
    HWND notifyHwnd,
    std::wstring wallpaperId,
    bool succeeded,
    bool userInitiated,
    std::wstring error) {

    if (!notifyHwnd || !::IsWindow(notifyHwnd)) {
        return;
    }
    auto payload = std::make_unique<LockSyncResultPayload>();
    payload->wallpaperId = std::move(wallpaperId);
    payload->succeeded = succeeded;
    payload->userInitiated = userInitiated;
    payload->error = std::move(error);

    if (::PostMessageW(
            notifyHwnd,
            WM_KINOWALL_LOCKSYNC_RESULT,
            0,
            reinterpret_cast<LPARAM>(payload.get()))) {
        payload.release();
    }
}

[[nodiscard]] bool IsLockScreenPointingTo(const std::wstring& expectedAbsPath) {
    try {
        const auto uri = winrt::Windows::System::UserProfile::LockScreen::OriginalImageFile();
        if (!uri) {
            return false;
        }
        const std::wstring rawUri = uri.AbsoluteUri().c_str();
        wchar_t localPath[MAX_PATH * 4]{};
        DWORD len = ARRAYSIZE(localPath);
        if (FAILED(::PathCreateFromUrlW(rawUri.c_str(), localPath, &len, 0))) {
            return false;
        }
        std::error_code ec;
        if (std::filesystem::equivalent(
                std::filesystem::path(localPath),
                std::filesystem::path(expectedAbsPath),
                ec)) {
            return true;
        }
        return ::_wcsicmp(localPath, expectedAbsPath.c_str()) == 0;
    } catch (...) {
        return false;
    }
}

[[nodiscard]] bool ApplyLockScreenImageWinRt(
    const std::wstring& absPath,
    uint64_t seq,
    std::wstring& outError) {

    auto formatWinRtErr = [](const wchar_t* stage, const winrt::hresult_error& e) -> std::wstring {
        std::wstring msg = std::wstring(stage) + L": " + FormatHResult(static_cast<HRESULT>(e.code()));
        if (!e.message().empty()) {
            msg += L" (";
            msg += e.message().c_str();
            msg += L")";
        }
        return msg;
    };

    try {
        const auto storageFile =
            winrt::Windows::Storage::StorageFile::GetFileFromPathAsync(absPath).get();
        if (!storageFile) {
            outError = L"StorageFile::GetFileFromPathAsync returned null.";
            return false;
        }
        if (g_wallpaperApplySeq.load(std::memory_order_acquire) != seq) {
            return true;
        }

        try {
            winrt::Windows::System::UserProfile::LockScreen::SetImageFileAsync(storageFile).get();
            return true;
        } catch (const winrt::hresult_error& fileErr) {
            if (g_wallpaperApplySeq.load(std::memory_order_acquire) != seq) {
                return true;
            }
            // Fallback to stream API if file-based activation hits a Windows sharing/broker quirk.
            try {
                const auto stream =
                    storageFile.OpenAsync(winrt::Windows::Storage::FileAccessMode::Read).get();
                if (stream && g_wallpaperApplySeq.load(std::memory_order_acquire) == seq) {
                    winrt::Windows::System::UserProfile::LockScreen::SetImageStreamAsync(stream).get();
                    return true;
                }
            } catch (const winrt::hresult_error& streamErr) {
                outError = formatWinRtErr(L"LockScreen::SetImageStreamAsync", streamErr);
                return false;
            }
            outError = formatWinRtErr(L"LockScreen::SetImageFileAsync", fileErr);
            return false;
        }
    } catch (const winrt::hresult_error& e) {
        outError = formatWinRtErr(L"StorageFile::GetFileFromPathAsync", e);
        return false;
    } catch (const std::exception& ex) {
        outError = L"LockScreen exception: " + Utf8ToWide(ex.what());
        return false;
    } catch (...) {
        outError = L"LockScreen sync failed with an unknown exception.";
        return false;
    }
}

}  // namespace

bool PrepareWallpaperCacheFile(
    const std::wstring& stillImagePath,
    const std::wstring& videoPath,
    const std::wstring& fallbackThumbPath,
    const std::wstring& cachedImagePath,
    bool regenerateCache,
    UINT maxWidth,
    std::wstring& outTargetPath,
    bool& outRegenerated,
    std::wstring* outError) {

    outTargetPath.clear();
    outRegenerated = false;
    if (cachedImagePath.empty()) {
        return false;
    }

    const std::wstring absCachePath = NormalizeAbsPath(cachedImagePath);
    std::error_code ec;
    bool cacheValid =
        std::filesystem::exists(absCachePath, ec) &&
        std::filesystem::file_size(absCachePath, ec) > 0;
    std::wstring extractErr;

    const bool hasVideo = !videoPath.empty() && std::filesystem::exists(videoPath, ec);
    const bool hasStill = !stillImagePath.empty() && std::filesystem::exists(stillImagePath, ec);

    if ((!cacheValid || regenerateCache) && (hasVideo || hasStill)) {
        std::wstring tempErr;
        if (ExtractWallpaperPreviewToJpeg(stillImagePath, videoPath, absCachePath, maxWidth, 0.92f, &tempErr)) {
            cacheValid = true;
            outRegenerated = true;
        } else if (!cacheValid) {
            extractErr = std::move(tempErr);
        }
    }

    if (outRegenerated || cacheValid) {
        outTargetPath = absCachePath;
        return true;
    }
    if (!fallbackThumbPath.empty() && std::filesystem::exists(fallbackThumbPath, ec)) {
        outTargetPath = NormalizeAbsPath(fallbackThumbPath);
        return true;
    }
    if (outError) {
        *outError = extractErr.empty() ? (L"Cached first-frame image not found: " + absCachePath) : std::move(extractErr);
    }
    return false;
}

void ApplyWallpaperFromSourceAsync(WallpaperApplyRequest request) {
    if (request.cachedImagePath.empty()) {
        return;
    }

    const uint64_t seq = g_wallpaperApplySeq.fetch_add(1, std::memory_order_acq_rel) + 1;

    std::thread([request = std::move(request), seq]() {
        try {
            // Coalesce rapid wallpaper clicks so Explorer & WIC aren't hammered for skipped intermediate selections.
            if (request.alwaysApplyDesktop || request.userInitiated) {
                ::Sleep(200);
                if (g_wallpaperApplySeq.load(std::memory_order_acquire) != seq) {
                    return;
                }
            }

            std::lock_guard lock(*g_wallpaperApplyMutex);
            if (g_wallpaperApplySeq.load(std::memory_order_acquire) != seq) {
                return;
            }

            const UINT cacheMaxWidth = static_cast<UINT>(std::max(3840, ::GetSystemMetrics(SM_CXSCREEN)));
            std::wstring applyTargetPath;
            bool regeneratedCache = false;
            std::wstring extractErr;
            if (!PrepareWallpaperCacheFile(
                    request.stillImagePath,
                    request.videoPath,
                    request.fallbackThumbPath,
                    request.cachedImagePath,
                    request.regenerateCache,
                    cacheMaxWidth,
                    applyTargetPath,
                    regeneratedCache,
                    &extractErr)) {
                if (request.syncLockScreen) {
                    PostLockSyncResult(
                        request.notifyHwnd,
                        request.wallpaperId,
                        false,
                        request.userInitiated,
                        std::move(extractErr));
                }
                return;
            }

            if (g_wallpaperApplySeq.load(std::memory_order_acquire) != seq) {
                return;
            }

            if (request.alwaysApplyDesktop || regeneratedCache) {
                ::SystemParametersInfoW(
                    SPI_SETDESKWALLPAPER,
                    0,
                    const_cast<LPWSTR>(applyTargetPath.c_str()),
                    SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
            }

            if (request.syncLockScreen && g_wallpaperApplySeq.load(std::memory_order_acquire) == seq) {
                bool needApply = true;
                bool ok = false;
                std::wstring lockErr;
                {
                    WinRtApartmentGuard winrtGuard;
                    if (!winrtGuard.initialized) {
                        lockErr = winrtGuard.error;
                    } else {
                        if (request.onlyIfLockTargetDiffers &&
                            !regeneratedCache &&
                            IsLockScreenPointingTo(applyTargetPath)) {
                            needApply = false;
                        } else {
                            ok = ApplyLockScreenImageWinRt(applyTargetPath, seq, lockErr);
                        }
                    }
                }

                if (needApply && g_wallpaperApplySeq.load(std::memory_order_acquire) == seq) {
                    PostLockSyncResult(
                        request.notifyHwnd,
                        request.wallpaperId,
                        ok,
                        request.userInitiated,
                        std::move(lockErr));
                }
            }
        } catch (const std::exception& ex) {
            LogNonFatalDiagnostic(L"APPLY_THREAD", Utf8ToWide(ex.what()).c_str());
        } catch (...) {
            LogNonFatalDiagnostic(L"APPLY_THREAD", L"Unexpected exception in ApplyWallpaperFromSourceAsync");
        }
    }).detach();
}

}  // namespace velodesk
